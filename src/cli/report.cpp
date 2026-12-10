#include "report.hpp"
#include "../inspect/line_reader.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

namespace fastlog::cli {

using inspect::Level;

namespace {

constexpr const char* DELIM_NAMES[] = {"','", "';'", "':'", "'='", "'\\t'", "'|'", "' '"};

// ANSI colors (only used when Config::color is set).
constexpr const char* kReset = "\x1b[0m";
constexpr const char* kFileColor = "\x1b[35m";
constexpr const char* kLineColor = "\x1b[32m";
constexpr const char* kSepColor = "\x1b[36m";
constexpr const char* kHitColor = "\x1b[1;31m";
constexpr const char* kDim = "\x1b[2m";
constexpr const char* kBold = "\x1b[1m";

const char* level_color(Level l) {
    switch (l) {
        case Level::Fatal: return "\x1b[1;37;41m";
        case Level::Error: return "\x1b[1;31m";
        case Level::Warning: return "\x1b[1;33m";
        case Level::Info: return "\x1b[36m";
        case Level::Debug:
        case Level::Trace: return "\x1b[2m";
        default: return "";
    }
}

std::string fixed(double v, int digits) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.*f", digits, v);
    return buf;
}

std::string pad_left(const std::string& s, size_t w) {
    return s.size() >= w ? s : std::string(w - s.size(), ' ') + s;
}
std::string pad_right(const std::string& s, size_t w) {
    return s.size() >= w ? s : s + std::string(w - s.size(), ' ');
}

inspect::SourceEncoding source_encoding(const FileStats& s) {
    // A search skips the encoding check: decide line by line.
    if (!s.byte_stats && s.encoding != FileStats::Encoding::UTF16LE && s.encoding != FileStats::Encoding::UTF16BE) {
        return s.has_bom ? inspect::SourceEncoding::Utf8 : inspect::SourceEncoding::Auto;
    }
    switch (s.encoding) {
        case FileStats::Encoding::UTF16LE: return inspect::SourceEncoding::Utf16LE;
        case FileStats::Encoding::UTF16BE: return inspect::SourceEncoding::Utf16BE;
        case FileStats::Encoding::EightBit: return s.has_bom ? inspect::SourceEncoding::Utf8 : inspect::SourceEncoding::EightBit;
        default: return inspect::SourceEncoding::Utf8;
    }
}

void print_top_delimiters(Out& out, const std::array<uint64_t, 7>& counts) {
    std::array<std::pair<uint64_t, int>, 7> sorted;
    for (int i = 0; i < 7; i++) sorted[i] = {counts[i], i};
    std::partial_sort(sorted.begin(), sorted.begin() + 3, sorted.end(),
                      [](const auto& a, const auto& b) { return a.first > b.first; });
    out << "top_delimiters:";
    for (int i = 0; i < 3 && sorted[i].first > 0; i++) out << " " << DELIM_NAMES[sorted[i].second];
    out << "\n";
}

// ---------------------------------------------------------------------------
// One printed line
// ---------------------------------------------------------------------------

void print_prefix(Out& out, const Config& cfg, const std::string& file, uint64_t line_no, char sep, Level level,
                  bool is_match) {
    if (cfg.multi_file) {
        if (cfg.color) out << kFileColor << file << kReset << kSepColor << sep << kReset;
        else out << file << sep;
    }
    const std::string num = std::to_string(line_no);
    if (cfg.color) {
        const char* lc = is_match ? level_color(level) : "";
        out << (*lc ? lc : kLineColor) << num << kReset << kSepColor << sep << kReset;
    } else {
        out << num << sep;
    }
}

// `hl` (only for matches): highlights the search hits, or with -o prints
// only them, one per line.
void print_line(Out& out, const Config& cfg, const std::string& file, uint64_t line_no, char sep, Level level,
                const std::string& text, bool truncated, bool is_match, inspect::Highlighter* hl) {
    if (cfg.only_matching) {
        if (!is_match || !hl) return;
        for (const auto& h : hl->spans(text.data(), text.size())) {
            print_prefix(out, cfg, file, line_no, sep, level, true);
            if (cfg.color) out << kHitColor;
            out << std::string_view(text).substr(h.first, h.second - h.first);
            if (cfg.color) out << kReset;
            out << '\n';
        }
        return;
    }
    print_prefix(out, cfg, file, line_no, sep, level, is_match);
    if (cfg.color && is_match && hl) {
        size_t at = 0;
        for (const auto& h : hl->spans(text.data(), text.size())) {
            out << std::string_view(text).substr(at, h.first - at) << kHitColor
                << std::string_view(text).substr(h.first, h.second - h.first) << kReset;
            at = h.second;
        }
        out << std::string_view(text).substr(at);
    } else {
        out << text;
    }
    if (truncated) out << (cfg.color ? "\x1b[2m [...]\x1b[0m" : " [...]");
    out << '\n';
}

// ---------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------

// Escapes and also repairs invalid UTF-8 (JSON must be valid UTF-8).
void json_string(Out& out, std::string_view s) {
    std::string o;
    o.reserve(s.size() + 2);
    o += '"';
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            switch (c) {
                case '"': o += "\\\""; break;
                case '\\': o += "\\\\"; break;
                case '\n': o += "\\n"; break;
                case '\r': o += "\\r"; break;
                case '\t': o += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                        o += buf;
                    } else {
                        o += static_cast<char>(c);
                    }
            }
            ++i;
            continue;
        }
        // Validate one UTF-8 sequence.
        size_t len = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c <= 0xDF ? 2 : 0;
        bool ok = len > 0 && i + len <= s.size();
        for (size_t k = 1; ok && k < len; ++k) ok = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (ok && len == 3) {
            const auto c1 = static_cast<unsigned char>(s[i + 1]);
            ok = !(c == 0xE0 && c1 < 0xA0) && !(c == 0xED && c1 >= 0xA0);
        }
        if (ok && len == 4) {
            const auto c1 = static_cast<unsigned char>(s[i + 1]);
            ok = !(c == 0xF0 && c1 < 0x90) && !(c == 0xF4 && c1 >= 0x90);
        }
        if (ok) {
            o.append(s.data() + i, len);
            i += len;
        } else {
            o += "\xEF\xBF\xBD";
            ++i;
        }
    }
    o += '"';
    out << o;
}

std::string lower_level_name(Level l) {
    std::string s = inspect::level_name(l);
    for (char& c : s) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return s == "-" ? "none" : s;
}

} // anonymous namespace

std::string format_number(uint64_t num) {
    std::string result = std::to_string(num);
    int pos = static_cast<int>(result.length()) - 3;
    while (pos > 0) {
        result.insert(static_cast<size_t>(pos), ",");
        pos -= 3;
    }
    return result;
}

std::string format_bytes(uint64_t bytes) {
    constexpr const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int idx = 0;
    double size = static_cast<double>(bytes);
    while (size >= 1024.0 && idx < 4) {
        size /= 1024.0;
        idx++;
    }
    char buf[32];
    if (idx == 0) std::snprintf(buf, sizeof(buf), "%llu %s", static_cast<unsigned long long>(bytes), units[0]);
    else std::snprintf(buf, sizeof(buf), "%.2f %s", size, units[idx]);
    return buf;
}

// ===========================================================================
// Statistics (default mode)
// ===========================================================================

void print_stats(Out& out, const FileStats& s) {
    out << "file=" << s.filename << "\n"
        << "lines=" << format_number(s.stats.lines) << "\n"
        << "bytes=" << format_bytes(s.total_bytes) << "\n"
        << "empty_lines=" << fixed(s.empty_line_percent(), 1) << "%\n"
        << "avg_line_length=" << fixed(s.avg_line_length(), 1) << "\n"
        << "max_line_length=" << format_number(s.stats.max_line_length) << "\n"
        << "encoding=" << s.encoding_str() << "\n"
        << "line_ending=" << s.line_ending_str() << "\n";
    // Malformed sequences inside a file that otherwise claims Unicode
    // (UTF-8 BOM, UTF-16) are worth flagging; for plain 8-bit files the
    // encoding line already says "not UTF-8".
    if (s.stats.invalid_sequences > 0 &&
        (s.has_bom || s.encoding == FileStats::Encoding::UTF16LE || s.encoding == FileStats::Encoding::UTF16BE)) {
        out << "invalid_sequences=" << format_number(s.stats.invalid_sequences) << "\n";
    }
    print_top_delimiters(out, s.stats.delimiters);
    out << "ascii_ratio=" << fixed(s.ascii_ratio(), 2) << "%\n";
    if (s.insights.enabled) {
        out << "errors=" << format_number(s.insights.errors()) << "\n"
            << "warnings=" << format_number(s.insights.warnings()) << "\n";
        if (s.insights.time_first != inspect::kNoTime) {
            out << "time_range=" << inspect::format_time(s.insights.time_first) << " .. "
                << inspect::format_time(s.insights.time_last) << "\n";
        }
    }
    if (s.compressed_bytes) out << "compressed=gzip, " << format_bytes(s.compressed_bytes) << "\n";
}

void print_aggregate(Out& out, const std::vector<FileStats>& files) {
    AggregateStats a;
    uint64_t errors = 0, warnings = 0;
    bool inspected = false;
    for (const auto& f : files) {
        a.add(f);
        errors += f.insights.errors();
        warnings += f.insights.warnings();
        inspected |= f.insights.enabled;
    }
    out << "=== AGGREGATE STATS ===\n"
        << "files=" << format_number(a.total_files) << "\n"
        << "total_lines=" << format_number(a.stats.lines) << "\n"
        << "total_bytes=" << format_bytes(a.total_bytes) << "\n"
        << "empty_lines=" << fixed(a.empty_line_percent(), 1) << "%\n"
        << "avg_line_length=" << fixed(a.avg_line_length(), 1) << "\n"
        << "max_line_length=" << format_number(a.stats.max_line_length) << "\n";
    print_top_delimiters(out, a.stats.delimiters);
    out << "ascii_ratio=" << fixed(a.ascii_ratio(), 2) << "%\n";
    if (inspected) {
        out << "errors=" << format_number(errors) << "\n"
            << "warnings=" << format_number(warnings) << "\n";
    }
}

// ===========================================================================
// Matching lines (with context)
// ===========================================================================

LinePrinter::LinePrinter(Out& out, const Config& cfg, std::string filename)
    : out_(out), cfg_(cfg), filename_(std::move(filename)) {
    if (cfg.query && cfg.query->has_text_criteria()) hl_ = std::make_unique<inspect::Highlighter>(*cfg.query);
}

struct LinePrinter::Batch {
    std::vector<inspect::Match> matches;
    std::string text;
    bool done = false;
};

struct LinePrinter::Workers {
    std::mutex mu;
    std::condition_variable work, done;
    std::deque<std::shared_ptr<Batch>> todo;    // not started yet
    std::deque<std::shared_ptr<Batch>> pending; // not written yet, in order
    std::vector<std::thread> threads;
    bool stop = false;
};

namespace {
constexpr size_t kBatchLines = 8192;
}

LinePrinter::~LinePrinter() {
    if (!workers_) return;
    {
        std::lock_guard<std::mutex> lock(workers_->mu);
        workers_->stop = true;
    }
    workers_->work.notify_all();
    for (std::thread& t : workers_->threads) t.join();
}

void LinePrinter::format_batch(Batch& b, inspect::LineReader& rd, inspect::Highlighter* hl) const {
    Out o(&b.text);
    for (const inspect::Match& m : b.matches) {
        bool tr = false;
        const std::string t = rd.text_at(m.offset, 64 * 1024, &tr);
        print_line(o, cfg_, filename_, m.line, ':', m.level, t, tr, true, hl);
    }
    o.flush();
}

void LinePrinter::submit() {
    if (batch_.empty()) return;
    auto b = std::make_shared<Batch>();
    b->matches.swap(batch_);
    if (!workers_) {
        unsigned n = std::thread::hardware_concurrency();
        n = std::max(1u, std::min(n, 8u));
        workers_ = std::make_unique<Workers>();
        for (unsigned i = 0; i < n; ++i) {
            workers_->threads.emplace_back([this] {
                inspect::LineReader rd;
                const bool ok = rd.open(std::filesystem::u8path(path_), enc_, data_start_);
                std::unique_ptr<inspect::Highlighter> hl;
                if (cfg_.query && cfg_.query->has_text_criteria()) hl = std::make_unique<inspect::Highlighter>(*cfg_.query);
                Workers& w = *workers_;
                for (;;) {
                    std::shared_ptr<Batch> job;
                    {
                        std::unique_lock<std::mutex> lock(w.mu);
                        w.work.wait(lock, [&] { return w.stop || !w.todo.empty(); });
                        if (w.todo.empty()) return;
                        job = std::move(w.todo.front());
                        w.todo.pop_front();
                    }
                    if (ok) format_batch(*job, rd, hl.get());
                    {
                        std::lock_guard<std::mutex> lock(w.mu);
                        job->done = true;
                    }
                    w.done.notify_all();
                }
            });
        }
    }
    {
        std::lock_guard<std::mutex> lock(workers_->mu);
        workers_->todo.push_back(b);
        workers_->pending.push_back(b);
    }
    workers_->work.notify_one();
    write_ready(false);
}

// Writes the finished batches at the front; waits for them if too many are
// in flight (memory) or `all`.
void LinePrinter::write_ready(bool all) {
    if (!workers_) return;
    Workers& w = *workers_;
    const size_t limit = all ? 0 : 3 * w.threads.size();
    for (;;) {
        std::shared_ptr<Batch> front;
        {
            std::unique_lock<std::mutex> lock(w.mu);
            if (w.pending.empty()) return;
            if (!w.pending.front()->done) {
                if (w.pending.size() <= limit) return;
                w.done.wait(lock, [&] { return w.pending.front()->done; });
            }
            front = std::move(w.pending.front());
            w.pending.pop_front();
        }
        out_ << front->text;
    }
}

void LinePrinter::begin(const std::string& path_utf8, uint64_t data_start, int utf16) {
    open(path_utf8, utf16 == 1   ? inspect::SourceEncoding::Utf16LE
                    : utf16 == 2 ? inspect::SourceEncoding::Utf16BE
                                 : inspect::SourceEncoding::Auto,
         data_start);
}

void LinePrinter::open(const std::string& path_utf8, inspect::SourceEncoding enc, uint64_t data_start) {
    path_ = path_utf8;
    enc_ = enc;
    data_start_ = data_start;
    rd_ = std::make_unique<inspect::LineReader>();
    failed_ = !rd_->open(std::filesystem::u8path(path_utf8), enc, data_start);
    if (failed_) std::fprintf(stderr, "%s: %s\n", filename_.c_str(), rd_->describe_error().c_str());
}

void LinePrinter::match(const inspect::Match& m) {
    if (failed_ || count_ >= cfg_.max_count) return;
    if (!cfg_.before && !cfg_.after) { // no context: in batches
        batch_.push_back(m);
        ++count_;
        if (batch_.size() >= kBatchLines) submit();
        return;
    }
    if (have_pending_) print_pending(m.line);
    pending_ = m;
    have_pending_ = true;
    ++count_;
}

void LinePrinter::finish() {
    if (have_pending_) print_pending(UINT64_MAX);
    have_pending_ = false;
    if (!batch_.empty()) {
        if (workers_) {
            submit();
        } else if (!failed_ && rd_) { // a small output: here
            Batch b;
            b.matches.swap(batch_);
            format_batch(b, *rd_, hl_.get());
            out_ << b.text;
        }
    }
    write_ready(true);
}

// Prints the pending match with the context lines around it; the lines
// after it stop before `next_line`, the next match.
void LinePrinter::print_pending(uint64_t next_line) {
    if (failed_ || !rd_) return;
    inspect::LineReader& rd = *rd_;
    const inspect::Match& m = pending_;
    if (m.line <= last_printed_) return; // already printed as context... can't be, but be safe
    const bool context = cfg_.before || cfg_.after;

    // Lines before the match, back to (not including) the last printed one.
    std::vector<std::pair<uint64_t, uint64_t>> pre; // line, offset
    uint64_t off = m.offset;
    for (unsigned k = 1; k <= cfg_.before; ++k) {
        if (m.line - k <= last_printed_ || m.line <= k) break;
        off = rd.prev_line_start(off);
        if (off == inspect::LineReader::kNone) break;
        pre.push_back({m.line - k, off});
    }
    std::reverse(pre.begin(), pre.end());
    const uint64_t first = pre.empty() ? m.line : pre.front().first;
    if (context && last_printed_ && first > last_printed_ + 1) {
        out_ << (cfg_.color ? "\x1b[36m--\x1b[0m\n" : "--\n");
    }
    for (const auto& [line, o] : pre) {
        bool tr = false;
        std::string t = rd.text_at(o, 64 * 1024, &tr);
        print_line(out_, cfg_, filename_, line, '-', Level::None, t, tr, false, nullptr);
    }
    bool tr = false;
    std::string t = rd.text_at(m.offset, 64 * 1024, &tr);
    print_line(out_, cfg_, filename_, m.line, ':', m.level, t, tr, true, hl_.get());
    last_printed_ = m.line;

    // Lines after, until the next match takes over.
    off = m.offset;
    for (unsigned k = 1; k <= cfg_.after; ++k) {
        if (m.line + k >= next_line) break;
        off = rd.next_line_start(off);
        if (off == inspect::LineReader::kNone) break;
        std::string ct = rd.text_at(off, 64 * 1024, &tr);
        print_line(out_, cfg_, filename_, m.line + k, '-', Level::None, ct, tr, false, nullptr);
        last_printed_ = m.line + k;
    }
}

void print_lines(Out& out, const FileStats& s, const Config& cfg) {
    const auto& matches = s.insights.matches;
    if (matches.empty()) return;
    LinePrinter p(out, cfg, s.filename);
    p.open(s.path_utf8, source_encoding(s), s.data_start);
    for (const inspect::Match& m : matches) p.match(m);
    p.finish();
}

void print_merged(Out& out, const std::vector<FileStats>& files, const Config& cfg) {
    struct Item {
        int64_t time;
        size_t file;
        size_t match;
    };
    std::vector<Item> items;
    for (size_t f = 0; f < files.size(); ++f) {
        const auto& ms = files[f].insights.matches;
        const size_t n = static_cast<size_t>(std::min<uint64_t>(ms.size(), cfg.max_count));
        int64_t last = inspect::kNoTime;
        for (size_t i = 0; i < n; ++i) {
            // A line without a timestamp stays right after the one above it.
            if (ms[i].time != inspect::kNoTime) last = ms[i].time;
            items.push_back({last, f, i});
        }
    }
    std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.time < b.time; });
    std::vector<std::unique_ptr<inspect::LineReader>> readers(files.size());
    std::unique_ptr<inspect::Highlighter> hl;
    if (cfg.query && cfg.query->has_text_criteria()) hl = std::make_unique<inspect::Highlighter>(*cfg.query);
    Config c = cfg;
    c.multi_file = true;
    for (const Item& it : items) {
        const FileStats& s = files[it.file];
        auto& rd = readers[it.file];
        if (!rd) {
            rd = std::make_unique<inspect::LineReader>();
            if (!rd->open(std::filesystem::u8path(s.path_utf8), source_encoding(s), s.data_start)) {
                std::fprintf(stderr, "%s: %s\n", s.filename.c_str(), rd->describe_error().c_str());
                continue;
            }
        }
        const inspect::Match& m = s.insights.matches[it.match];
        bool tr = false;
        const std::string t = rd->text_at(m.offset, 64 * 1024, &tr);
        print_line(out, c, s.filename, m.line, ':', m.level, t, tr, true, hl.get());
    }
}

// ===========================================================================
// Summary report
// ===========================================================================

namespace {

std::string format_duration(int64_t ms) {
    if (ms < 1000) return std::to_string(std::max<int64_t>(ms, 1)) + " ms";
    const double s = static_cast<double>(ms) / 1000.0;
    if (s < 120) return fixed(s, s < 10 ? 1 : 0) + " s";
    if (s < 7200) return fixed(s / 60, 0) + " min";
    if (s < 172800) return fixed(s / 3600, s < 36000 ? 1 : 0) + " h";
    return fixed(s / 86400, 1) + " days";
}

void print_histogram(Out& out, const inspect::Result& r, uint64_t file_size, bool color) {
    // 120 buckets -> 60 columns
    constexpr int kCols = 60;
    std::array<uint64_t, kCols> col{};
    std::array<uint64_t, kCols> err{};
    uint64_t peak = 0;
    const inspect::PositionHistogram h = inspect::position_histogram(r, file_size);
    for (int i = 0; i < inspect::kHistogramBuckets; ++i) {
        const int c = i * kCols / inspect::kHistogramBuckets;
        col[c] += h.errors[i] + h.warnings[i];
        err[c] += h.errors[i];
    }
    for (auto v : col) peak = std::max(peak, v);
    if (peak == 0) return;
    static const char* const kBars[] = {"\xE2\x96\x81", "\xE2\x96\x82", "\xE2\x96\x83", "\xE2\x96\x84",
                                        "\xE2\x96\x85", "\xE2\x96\x86", "\xE2\x96\x87", "\xE2\x96\x88"};
    out << "Where in the file (start to end, errors red, warnings yellow)\n  |";
    for (int c = 0; c < kCols; ++c) {
        if (col[c] == 0) {
            out << ' ';
            continue;
        }
        const int h = static_cast<int>((col[c] * 7 + peak - 1) / peak);
        if (color) out << (err[c] ? "\x1b[31m" : "\x1b[33m");
        out << kBars[std::min(h, 7)];
        if (color) out << kReset;
    }
    out << "|\n";
}

// Errors/warnings over the log's time span (when it has timestamps).
bool print_time_histogram(Out& out, const inspect::Result& r, bool color) {
    if (r.time_counts.empty() || r.time_first == inspect::kNoTime || r.time_last <= r.time_first) return false;
    // One column covers at least one time bucket; a log spanning fewer than
    // ten buckets gets the position histogram instead.
    const int64_t unit = std::max<int64_t>(r.time_unit, 1);
    const int64_t buckets = (r.time_last - r.time_first) / unit + 1;
    if (buckets < 10) return false;
    constexpr int kMaxCols = 60;
    const int cols = static_cast<int>(std::min<int64_t>(buckets, kMaxCols));
    std::array<uint64_t, kMaxCols> col{}, err{};
    const double span = static_cast<double>(r.time_last - r.time_first) + 1;
    for (const auto& tc : r.time_counts) {
        const int64_t t = std::max(tc.t, r.time_first);
        const int c = std::min(cols - 1, static_cast<int>((t - r.time_first) / span * cols));
        col[c] += tc.errors + tc.warnings;
        err[c] += tc.errors;
    }
    uint64_t peak = 0;
    for (int c = 0; c < cols; ++c) peak = std::max(peak, col[c]);
    if (peak == 0) return false;
    static const char* const kBars[] = {"\xE2\x96\x81", "\xE2\x96\x82", "\xE2\x96\x83", "\xE2\x96\x84",
                                        "\xE2\x96\x85", "\xE2\x96\x86", "\xE2\x96\x87", "\xE2\x96\x88"};
    out << "When (errors red, warnings yellow; one column = " << format_duration(static_cast<int64_t>(span / cols))
        << ")\n  |";
    for (int c = 0; c < cols; ++c) {
        if (col[c] == 0) {
            out << ' ';
            continue;
        }
        const int h = static_cast<int>((col[c] * 7 + peak - 1) / peak);
        if (color) out << (err[c] ? "\x1b[31m" : "\x1b[33m");
        out << kBars[std::min(h, 7)];
        if (color) out << kReset;
    }
    out << "|\n";
    const std::string a = inspect::format_time(r.time_first), b = inspect::format_time(r.time_last);
    const size_t width = static_cast<size_t>(cols);
    if (width >= a.size() + b.size() + 1) {
        out << "   " << a << std::string(width - a.size() - b.size(), ' ') << b << "\n";
    } else {
        out << "   " << a << "  to  " << b << "\n";
    }
    // The busiest stretch, in words.
    int best = 0;
    for (int c = 1; c < cols; ++c) {
        if (col[c] > col[best]) best = c;
    }
    const int64_t from = r.time_first + static_cast<int64_t>(span * best / cols);
    out << (color ? kDim : "") << "  most problems around " << inspect::format_time(from) << " (" << format_number(col[best])
        << " in that column)" << (color ? kReset : "") << "\n";
    return true;
}

} // anonymous namespace

void print_summary(Out& out, const FileStats& s, const Config& cfg) {
    const inspect::Result& r = s.insights;
    const bool c = cfg.color;
    out << (c ? kBold : "") << "== " << s.filename << (c ? kReset : "") << "  (" << format_bytes(s.total_bytes) << ", "
        << format_number(s.stats.lines) << " lines, " << s.encoding_str() << ", " << s.line_ending_str()
        << (s.compressed_bytes ? ", gzip" : "") << ")\n";
    if (r.time_first != inspect::kNoTime) {
        out << "Time    " << inspect::format_time(r.time_first) << "  to  " << inspect::format_time(r.time_last) << "  ("
            << format_duration(r.time_last - r.time_first) << ")\n";
    }

    out << "Levels" << (c ? kDim : "") << "  (entries; from the level field, or from keywords if there is none)"
        << (c ? kReset : "") << "\n";
    const Level order[] = {Level::Fatal, Level::Error, Level::Warning, Level::Info, Level::Debug, Level::Trace, Level::None};
    for (Level l : order) {
        const uint64_t v = r.level_lines[static_cast<int>(l)];
        if (v == 0 && (l == Level::Fatal || l == Level::Trace)) continue;
        const double pct = r.lines ? 100.0 * static_cast<double>(v) / static_cast<double>(r.lines) : 0.0;
        const std::string name = l == Level::None ? "(none)" : inspect::level_name(l);
        out << "  " << (c && v ? level_color(l) : "") << pad_right(name, 7) << (c ? kReset : "")
            << pad_left(format_number(v), 14) << "  " << pad_left(fixed(pct, pct < 10 ? 2 : 1), 6) << "%\n";
    }
    if (r.continuation_lines) {
        const double pct = r.lines ? 100.0 * static_cast<double>(r.continuation_lines) / static_cast<double>(r.lines) : 0.0;
        out << "  " << pad_right("+lines", 7) << pad_left(format_number(r.continuation_lines), 14) << "  "
            << pad_left(fixed(pct, pct < 10 ? 2 : 1), 6) << "%" << (c ? kDim : "")
            << "  belong to the entry above them (stack traces, wrapped text)" << (c ? kReset : "") << "\n";
    }

    std::vector<std::pair<uint64_t, int>> kws;
    for (int i = 0; i < inspect::kKeywordCount; ++i) {
        if (r.keyword_lines[i]) kws.push_back({r.keyword_lines[i], i});
    }
    std::sort(kws.rbegin(), kws.rend());
    if (!kws.empty()) {
        out << "Keywords (lines containing)\n";
        for (const auto& [v, i] : kws) {
            out << "  " << pad_right(inspect::kKeywords[i].text, 20) << pad_left(format_number(v), 12) << "\n";
        }
    }

    if (!r.groups.empty()) {
        if (cfg.have_baseline) {
            size_t fresh = 0;
            uint64_t fresh_lines = 0;
            for (const auto& g : r.groups) {
                if (!cfg.baseline.count(g.pattern)) {
                    ++fresh;
                    fresh_lines += g.count;
                }
            }
            out << (c && fresh ? "\x1b[1;31m" : "") << "New compared to the baseline: " << format_number(fresh)
                << " kind(s) of error/warning, " << format_number(fresh_lines) << " entries" << (c ? kReset : "") << "\n";
        }
        out << "Most frequent errors and warnings (numbers replaced by #)\n";
        out << (c ? kDim : "") << "  " << pad_left("count", 10) << "  level  " << pad_left("first", 10) << "  pattern"
            << (c ? kReset : "") << "\n";
        // With a baseline, new kinds are listed first.
        std::vector<const inspect::Group*> list;
        for (const auto& g : r.groups) list.push_back(&g);
        if (cfg.have_baseline) {
            std::stable_partition(list.begin(), list.end(), [&](const inspect::Group* g) { return !cfg.baseline.count(g->pattern); });
        }
        const size_t n = std::min(cfg.top, list.size());
        for (size_t i = 0; i < n; ++i) {
            const inspect::Group& g = *list[i];
            const bool fresh = cfg.have_baseline && !cfg.baseline.count(g.pattern);
            out << "  " << pad_left(format_number(g.count), 10) << "  " << (c ? level_color(g.level) : "")
                << pad_right(inspect::level_name(g.level), 5) << (c ? kReset : "") << "  "
                << pad_left("L" + std::to_string(g.first_line), 10) << "  " << (fresh ? (c ? "\x1b[1;31mNEW\x1b[0m " : "NEW ") : "")
                << g.pattern << "\n";
        }
        if (list.size() > n) {
            out << (c ? kDim : "") << "  ... " << format_number(list.size() - n)
                << " more (--top N to see more)" << (c ? kReset : "") << "\n";
        }
    }
    if (!print_time_histogram(out, r, c)) print_histogram(out, r, s.total_bytes, c);
}

void print_summary_total(Out& out, const std::vector<FileStats>& files) {
    std::array<uint64_t, inspect::kLevelCount> lv{};
    uint64_t lines = 0, bytes = 0;
    for (const auto& f : files) {
        for (int i = 0; i < inspect::kLevelCount; ++i) lv[i] += f.insights.level_lines[i];
        lines += f.insights.lines;
        bytes += f.total_bytes;
    }
    out << "== TOTAL  (" << format_number(files.size()) << " files, " << format_bytes(bytes) << ", "
        << format_number(lines) << " lines)\n";
    out << "  errors   " << pad_left(format_number(lv[static_cast<int>(Level::Error)] + lv[static_cast<int>(Level::Fatal)]), 14)
        << "\n  warnings " << pad_left(format_number(lv[static_cast<int>(Level::Warning)]), 14) << "\n";
    // Files with the most errors
    std::vector<std::pair<uint64_t, const FileStats*>> worst;
    for (const auto& f : files) {
        if (f.insights.errors() + f.insights.warnings()) worst.push_back({f.insights.errors() * 1000000 + f.insights.warnings(), &f});
    }
    std::sort(worst.begin(), worst.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    if (!worst.empty()) {
        out << "Files with the most errors\n";
        for (size_t i = 0; i < std::min<size_t>(10, worst.size()); ++i) {
            const FileStats& f = *worst[i].second;
            out << "  " << pad_left(format_number(f.insights.errors()), 10) << " errors " << pad_left(format_number(f.insights.warnings()), 10)
                << " warnings  " << f.filename << "\n";
        }
    }
}

// ===========================================================================
// JSON
// ===========================================================================

void print_json(Out& out, const std::vector<FileStats>& files, const Config& cfg, const char* version) {
    out << "{\"version\":";
    json_string(out, version);
    out << ",\"files\":[";
    bool first_file = true;
    std::array<uint64_t, inspect::kLevelCount> total_lv{};
    const bool levels = cfg.mode == Mode::Stats || cfg.mode == Mode::Summary;
    uint64_t total_lines = 0, total_bytes = 0, total_selected = 0, ok_files = 0;
    for (const FileStats& s : files) {
        out << (first_file ? "\n" : ",\n");
        first_file = false;
        out << "{\"file\":";
        json_string(out, s.filename);
        if (!s.ok()) {
            out << ",\"error\":";
            json_string(out, s.error_message);
            out << "}";
            continue;
        }
        ++ok_files;
        const inspect::Result& r = s.insights;
        total_lines += s.stats.lines;
        total_bytes += s.total_bytes;
        total_selected += r.selected;
        for (int i = 0; i < inspect::kLevelCount; ++i) total_lv[i] += r.level_lines[i];

        out << ",\"bytes\":" << std::to_string(s.total_bytes) << ",\"lines\":" << std::to_string(s.stats.lines);
        // Without byte statistics (a plain search skips them) these would be zeros.
        if (s.byte_stats) {
            out << ",\"empty_lines\":" << std::to_string(s.stats.empty_lines) << ",\"max_line_length\":"
                << std::to_string(s.stats.max_line_length) << ",\"avg_line_length\":" << fixed(s.avg_line_length(), 2)
                << ",\"encoding\":";
            json_string(out, s.encoding_str());
            out << ",\"line_ending\":";
            json_string(out, s.line_ending_str());
            out << ",\"ascii_ratio\":" << fixed(s.ascii_ratio(), 2);
        }
        if (s.compressed_bytes) out << ",\"compressed_bytes\":" << std::to_string(s.compressed_bytes);
        if (r.enabled) {
            if (r.time_first != inspect::kNoTime) {
                out << ",\"first_time\":";
                json_string(out, inspect::format_time(r.time_first, true));
                out << ",\"last_time\":";
                json_string(out, inspect::format_time(r.time_last, true));
            }
            // A search only looks at the lines it selects: no level counts then.
            if (levels) {
                out << ",\"errors\":" << std::to_string(r.errors()) << ",\"warnings\":" << std::to_string(r.warnings())
                    << ",\"continuation_lines\":" << std::to_string(r.continuation_lines) << ",\"levels\":{";
                for (int i = inspect::kLevelCount - 1; i >= 0; --i) {
                    out << "\"" << lower_level_name(static_cast<Level>(i)) << "\":" << std::to_string(r.level_lines[i])
                        << (i ? "," : "");
                }
                out << "},\"keywords\":{";
                bool first = true;
                for (int i = 0; i < inspect::kKeywordCount; ++i) {
                    if (!r.keyword_lines[i]) continue;
                    out << (first ? "" : ",");
                    first = false;
                    json_string(out, inspect::kKeywords[i].text);
                    out << ":" << std::to_string(r.keyword_lines[i]);
                }
                out << "}";
            }
        }
        if (cfg.mode == Mode::Lines || cfg.mode == Mode::Count || cfg.mode == Mode::Files) {
            out << ",\"matching_lines\":" << std::to_string(r.selected);
        }
        if (cfg.mode == Mode::Lines && !r.matches.empty()) {
            inspect::LineReader rd;
            const bool readable = rd.open(std::filesystem::u8path(s.path_utf8), source_encoding(s), s.data_start);
            out << ",\"matches\":[";
            const size_t n = static_cast<size_t>(std::min<uint64_t>(r.matches.size(), cfg.max_count));
            for (size_t i = 0; i < n; ++i) {
                const inspect::Match& m = r.matches[i];
                out << (i ? ",\n" : "\n") << "{\"line\":" << std::to_string(m.line) << ",\"level\":\""
                    << lower_level_name(m.level) << "\"";
                if (m.time != inspect::kNoTime) {
                    out << ",\"time\":";
                    json_string(out, inspect::format_time(m.time, true));
                }
                if (m.flags & inspect::kMatchContinuation) out << ",\"continuation\":true";
                out << ",\"text\":";
                json_string(out, readable ? rd.text_at(m.offset) : std::string());
                out << "}";
            }
            out << "]";
        }
        if (cfg.mode == Mode::Summary) {
            out << ",\"groups\":[";
            const size_t n = std::min(cfg.top, r.groups.size());
            for (size_t i = 0; i < n; ++i) {
                const inspect::Group& g = r.groups[i];
                out << (i ? ",\n" : "\n") << "{\"count\":" << std::to_string(g.count) << ",\"level\":\""
                    << lower_level_name(g.level) << "\",\"first_line\":" << std::to_string(g.first_line);
                if (cfg.have_baseline) out << ",\"new\":" << (cfg.baseline.count(g.pattern) ? "false" : "true");
                out << ",\"pattern\":";
                json_string(out, g.pattern);
                out << "}";
            }
            const inspect::PositionHistogram h = inspect::position_histogram(r, s.total_bytes);
            out << "],\"histogram\":{\"buckets\":" << std::to_string(inspect::kHistogramBuckets) << ",\"errors\":[";
            for (int i = 0; i < inspect::kHistogramBuckets; ++i) out << (i ? "," : "") << std::to_string(h.errors[i]);
            out << "],\"warnings\":[";
            for (int i = 0; i < inspect::kHistogramBuckets; ++i) out << (i ? "," : "") << std::to_string(h.warnings[i]);
            out << "]},\"timeline\":{\"unit_ms\":" << std::to_string(r.time_unit) << ",\"buckets\":[";
            for (size_t i = 0; i < r.time_counts.size(); ++i) {
                const auto& tc = r.time_counts[i];
                out << (i ? "," : "") << "{\"t\":";
                json_string(out, inspect::format_time(tc.t));
                out << ",\"errors\":" << std::to_string(tc.errors) << ",\"warnings\":" << std::to_string(tc.warnings) << "}";
            }
            out << "]}";
        }
        out << "}";
    }
    out << "\n],\"total\":{\"files\":" << std::to_string(ok_files) << ",\"bytes\":" << std::to_string(total_bytes)
        << ",\"lines\":" << std::to_string(total_lines);
    if (levels) {
        out << ",\"errors\":"
            << std::to_string(total_lv[static_cast<int>(Level::Error)] + total_lv[static_cast<int>(Level::Fatal)])
            << ",\"warnings\":" << std::to_string(total_lv[static_cast<int>(Level::Warning)]);
    }
    if (cfg.mode == Mode::Lines || cfg.mode == Mode::Count || cfg.mode == Mode::Files) {
        out << ",\"matching_lines\":" << std::to_string(total_selected);
    }
    out << "}}\n";
}

} // namespace fastlog::cli
