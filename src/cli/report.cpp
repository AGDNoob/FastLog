#include "report.hpp"
#include "../inspect/line_reader.hpp"

#include <algorithm>
#include <array>
#include <cstdio>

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
// Highlighting search hits in a printed line
// ---------------------------------------------------------------------------

inline unsigned char up(unsigned char c) { return inspect::ascii_upper(c); }
inline bool word_byte(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
}

std::vector<std::pair<size_t, size_t>> find_hits(const std::string& text, const Config& cfg) {
    std::vector<std::pair<size_t, size_t>> hits;
    for (const std::string& pat : cfg.search) {
        if (pat.empty() || pat.size() > text.size()) continue;
        bool cs = cfg.case_mode == inspect::CaseMode::Sensitive;
        if (cfg.case_mode == inspect::CaseMode::Smart) {
            for (char c : pat) cs |= (c >= 'A' && c <= 'Z');
        }
        for (size_t i = 0; i + pat.size() <= text.size(); ++i) {
            bool eq = true;
            for (size_t k = 0; k < pat.size() && eq; ++k) {
                const auto a = static_cast<unsigned char>(text[i + k]), b = static_cast<unsigned char>(pat[k]);
                eq = cs ? a == b : up(a) == up(b);
            }
            if (!eq) continue;
            if (cfg.whole_word) {
                const bool l = i == 0 || !word_byte(static_cast<unsigned char>(text[i - 1]));
                const bool r = i + pat.size() == text.size() || !word_byte(static_cast<unsigned char>(text[i + pat.size()]));
                if (!l || !r) continue;
            }
            hits.push_back({i, i + pat.size()});
        }
    }
    std::sort(hits.begin(), hits.end());
    // merge overlaps
    std::vector<std::pair<size_t, size_t>> merged;
    for (const auto& h : hits) {
        if (!merged.empty() && h.first <= merged.back().second) {
            merged.back().second = std::max(merged.back().second, h.second);
        } else {
            merged.push_back(h);
        }
    }
    return merged;
}

void print_line(Out& out, const Config& cfg, const std::string& file, uint64_t line_no, char sep, Level level,
                const std::string& text, bool truncated, bool is_match) {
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
    if (cfg.color && is_match && !cfg.search.empty()) {
        size_t at = 0;
        for (const auto& h : find_hits(text, cfg)) {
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
    }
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

void print_lines(Out& out, const FileStats& s, const Config& cfg) {
    const auto& matches = s.insights.matches;
    if (matches.empty()) return;
    inspect::LineReader rd;
    if (!rd.open(std::filesystem::u8path(s.path_utf8), source_encoding(s), s.data_start)) {
        std::fprintf(stderr, "%s: %s\n", s.filename.c_str(), rd.describe_error().c_str());
        return;
    }
    const bool context = cfg.before || cfg.after;
    uint64_t last_printed = 0; // line number; 0 = nothing yet
    const size_t n = static_cast<size_t>(std::min<uint64_t>(matches.size(), cfg.max_count));
    for (size_t i = 0; i < n; ++i) {
        const inspect::Match& m = matches[i];
        if (m.line <= last_printed) continue; // already printed as context... can't be, but be safe

        // Lines before the match, back to (not including) the last printed one.
        std::vector<std::pair<uint64_t, uint64_t>> pre; // line, offset
        uint64_t off = m.offset;
        for (unsigned k = 1; k <= cfg.before; ++k) {
            if (m.line - k <= last_printed || m.line <= k) break;
            off = rd.prev_line_start(off);
            if (off == inspect::LineReader::kNone) break;
            pre.push_back({m.line - k, off});
        }
        std::reverse(pre.begin(), pre.end());
        const uint64_t first = pre.empty() ? m.line : pre.front().first;
        if (context && last_printed && first > last_printed + 1) {
            out << (cfg.color ? "\x1b[36m--\x1b[0m\n" : "--\n");
        }
        for (const auto& [line, o] : pre) {
            bool tr = false;
            std::string t = rd.text_at(o, 64 * 1024, &tr);
            print_line(out, cfg, s.filename, line, '-', Level::None, t, tr, false);
        }
        bool tr = false;
        std::string t = rd.text_at(m.offset, 64 * 1024, &tr);
        print_line(out, cfg, s.filename, m.line, ':', m.level, t, tr, true);
        last_printed = m.line;

        // Lines after, until the next match takes over.
        const uint64_t next_match = i + 1 < n ? matches[i + 1].line : UINT64_MAX;
        off = m.offset;
        for (unsigned k = 1; k <= cfg.after; ++k) {
            if (m.line + k >= next_match) break;
            off = rd.next_line_start(off);
            if (off == inspect::LineReader::kNone) break;
            std::string ct = rd.text_at(off, 64 * 1024, &tr);
            print_line(out, cfg, s.filename, m.line + k, '-', Level::None, ct, tr, false);
            last_printed = m.line + k;
        }
    }
}

// ===========================================================================
// Summary report
// ===========================================================================

namespace {

void print_histogram(Out& out, const inspect::Result& r, bool color) {
    // 120 buckets -> 60 columns
    constexpr int kCols = 60;
    std::array<uint64_t, kCols> col{};
    std::array<uint64_t, kCols> err{};
    uint64_t peak = 0;
    for (int i = 0; i < inspect::kHistogramBuckets; ++i) {
        const int c = i * kCols / inspect::kHistogramBuckets;
        col[c] += r.hist_errors[i] + r.hist_warnings[i];
        err[c] += r.hist_errors[i];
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

} // anonymous namespace

void print_summary(Out& out, const FileStats& s, const Config& cfg) {
    const inspect::Result& r = s.insights;
    const bool c = cfg.color;
    out << (c ? kBold : "") << "== " << s.filename << (c ? kReset : "") << "  (" << format_bytes(s.total_bytes) << ", "
        << format_number(s.stats.lines) << " lines, " << s.encoding_str() << ", " << s.line_ending_str() << ")\n";

    out << "Levels" << (c ? kDim : "") << "  (from the level field; lines without one: from keywords)" << (c ? kReset : "")
        << "\n";
    const Level order[] = {Level::Fatal, Level::Error, Level::Warning, Level::Info, Level::Debug, Level::Trace, Level::None};
    for (Level l : order) {
        const uint64_t v = r.level_lines[static_cast<int>(l)];
        if (v == 0 && (l == Level::Fatal || l == Level::Trace)) continue;
        const double pct = r.lines ? 100.0 * static_cast<double>(v) / static_cast<double>(r.lines) : 0.0;
        const std::string name = l == Level::None ? "(none)" : inspect::level_name(l);
        out << "  " << (c && v ? level_color(l) : "") << pad_right(name, 7) << (c ? kReset : "")
            << pad_left(format_number(v), 14) << "  " << pad_left(fixed(pct, pct < 10 ? 2 : 1), 6) << "%\n";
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
        out << "Most frequent errors and warnings (numbers replaced by #)\n";
        out << (c ? kDim : "") << "  " << pad_left("count", 10) << "  level  " << pad_left("first", 10) << "  pattern"
            << (c ? kReset : "") << "\n";
        const size_t n = std::min(cfg.top, r.groups.size());
        for (size_t i = 0; i < n; ++i) {
            const inspect::Group& g = r.groups[i];
            out << "  " << pad_left(format_number(g.count), 10) << "  " << (c ? level_color(g.level) : "")
                << pad_right(inspect::level_name(g.level), 5) << (c ? kReset : "") << "  "
                << pad_left("L" + std::to_string(g.first_line), 10) << "  " << g.pattern << "\n";
        }
        if (r.groups.size() > n) {
            out << (c ? kDim : "") << "  ... " << format_number(r.groups.size() - n)
                << " more (--top N to see more)" << (c ? kReset : "") << "\n";
        }
    }
    print_histogram(out, r, c);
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

        out << ",\"bytes\":" << std::to_string(s.total_bytes) << ",\"lines\":" << std::to_string(s.stats.lines)
            << ",\"empty_lines\":" << std::to_string(s.stats.empty_lines) << ",\"max_line_length\":"
            << std::to_string(s.stats.max_line_length) << ",\"avg_line_length\":" << fixed(s.avg_line_length(), 2)
            << ",\"encoding\":";
        json_string(out, s.encoding_str());
        out << ",\"line_ending\":";
        json_string(out, s.line_ending_str());
        out << ",\"ascii_ratio\":" << fixed(s.ascii_ratio(), 2);
        if (r.enabled) {
            out << ",\"errors\":" << std::to_string(r.errors()) << ",\"warnings\":" << std::to_string(r.warnings())
                << ",\"levels\":{";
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
                    << lower_level_name(m.level) << "\",\"text\":";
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
                    << lower_level_name(g.level) << "\",\"first_line\":" << std::to_string(g.first_line)
                    << ",\"pattern\":";
                json_string(out, g.pattern);
                out << "}";
            }
            out << "],\"histogram\":{\"buckets\":" << std::to_string(inspect::kHistogramBuckets) << ",\"errors\":[";
            for (int i = 0; i < inspect::kHistogramBuckets; ++i) out << (i ? "," : "") << std::to_string(r.hist_errors[i]);
            out << "],\"warnings\":[";
            for (int i = 0; i < inspect::kHistogramBuckets; ++i) out << (i ? "," : "") << std::to_string(r.hist_warnings[i]);
            out << "]}";
        }
        out << "}";
    }
    out << "\n],\"total\":{\"files\":" << std::to_string(ok_files) << ",\"bytes\":" << std::to_string(total_bytes)
        << ",\"lines\":" << std::to_string(total_lines) << ",\"errors\":"
        << std::to_string(total_lv[static_cast<int>(Level::Error)] + total_lv[static_cast<int>(Level::Fatal)])
        << ",\"warnings\":" << std::to_string(total_lv[static_cast<int>(Level::Warning)]);
    if (cfg.mode == Mode::Lines || cfg.mode == Mode::Count || cfg.mode == Mode::Files) {
        out << ",\"matching_lines\":" << std::to_string(total_selected);
    }
    out << "}}\n";
}

} // namespace fastlog::cli
