#include "follow.hpp"

#include "../inspect/inspector.hpp"
#include "../inspect/textscan.hpp"
#include "../platform/platform.hpp"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>

namespace fastlog::cli {

namespace {

constexpr size_t kBufBytes = 16u << 20;   // most new bytes handled per step
constexpr uint64_t kSeedBytes = 64 * 1024; // lines before the start that set up the entry state
constexpr size_t kHeadBytes = 256;        // compared to notice a replaced file

struct Watched {
    InputEntry entry;
    std::filesystem::path native;
    // The file stays open: after log rotation by renaming, the rest of the
    // old file is still read through it before the new file is followed.
    std::unique_ptr<platform::InputFile> file;
    std::filesystem::path read_path; // opens the open file (lines are read back through it)
    bool track_path = false;         // read_path follows the file when it is renamed
    int utf16 = 0;         // 0 = 8-bit/UTF-8, 1 = UTF-16 LE, 2 = UTF-16 BE
    uint64_t data_start = 0;
    uint64_t pos = 0;      // everything before this is done; a line start
    uint64_t line = 0;     // lines before pos
    std::string head;      // first bytes of the file as last seen
    inspect::EntryState state;
    bool unavailable = false;
};

bool newline_at(const char* p, int utf16) {
    if (utf16 == 1) return p[0] == '\n' && p[1] == 0;
    if (utf16 == 2) return p[0] == 0 && p[1] == '\n';
    return *p == '\n';
}

// Length of the complete lines at the start of p[0, n): up to and including
// the last line break. 0 if there is none.
size_t complete_lines(const char* p, size_t n, int utf16) {
    const size_t unit = utf16 ? 2 : 1;
    n -= n % unit;
    for (size_t i = n; i >= unit; i -= unit) {
        if (newline_at(p + i - unit, utf16)) return i;
    }
    return 0;
}

uint64_t align(const Watched& w, uint64_t off) {
    return w.utf16 ? w.data_start + ((off - w.data_start) & ~uint64_t(1)) : off;
}

// End of the last complete line in [data_start, size).
uint64_t last_line_end(platform::InputFile& f, const Watched& w, uint64_t size, std::vector<char>& buf) {
    uint64_t off = size;
    while (off > w.data_start) {
        const uint64_t from = align(w, off - std::min<uint64_t>(1u << 20, off - w.data_start));
        const size_t n = static_cast<size_t>(off - from);
        if (f.read_at(from, buf.data(), n) != n) return w.data_start;
        const size_t k = complete_lines(buf.data(), n, w.utf16);
        if (k) return from + k;
        off = from;
    }
    return w.data_start;
}

// First line start at or after `at` (a line starts after a line break).
uint64_t next_line_start(platform::InputFile& f, const Watched& w, uint64_t at, uint64_t end, std::vector<char>& buf) {
    if (at <= w.data_start) return w.data_start;
    const size_t unit = w.utf16 ? 2 : 1;
    uint64_t off = at - unit;
    while (off < end) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), end - off));
        const size_t got = f.read_at(off, buf.data(), want);
        for (size_t i = 0; i + unit <= got; i += unit) {
            if (newline_at(buf.data() + i, w.utf16)) return off + i + unit;
        }
        if (got < want || got < unit) break;
        off += got - got % unit;
    }
    return end;
}

uint64_t count_lines(platform::InputFile& f, const Watched& w, uint64_t from, uint64_t to, std::vector<char>& buf) {
    uint64_t n = 0;
    for (uint64_t off = from; off < to;) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), to - off));
        const size_t got = f.read_at(off, buf.data(), want);
        if (!w.utf16) {
            n += inspect::count_newlines(buf.data(), got);
        } else {
            for (size_t i = 0; i + 2 <= got; i += 2) n += newline_at(buf.data() + i, w.utf16);
        }
        if (got < want) break;
        off += got;
    }
    return n;
}

void feed(inspect::ChunkInspector& ins, const Watched& w, const char* p, size_t n, uint64_t off) {
    if (w.utf16) ins.feed_utf16(reinterpret_cast<const unsigned char*>(p), n, w.utf16 == 2, off);
    else ins.feed(p, n, off);
}

// Inspects the complete lines [a, b). With `seed`, the entry state comes
// from the lines before `a`, otherwise from w.state. Updates w.state.
inspect::Result inspect_range(platform::InputFile& f, const inspect::Query& q, Watched& w, uint64_t a, uint64_t b,
                              std::vector<char>& buf, bool seed) {
    inspect::ChunkInspector ins(q, b);
    if (!seed) {
        ins.set_entry_state(w.state);
    } else if (!w.utf16 && a > w.data_start) {
        const uint64_t from = a - std::min<uint64_t>(kSeedBytes, a - w.data_start);
        const size_t n = static_cast<size_t>(a - from);
        if (f.read_at(from, buf.data(), n) == n) ins.seed(buf.data(), n, from == w.data_start);
    }
    for (uint64_t off = a; off < b;) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), b - off));
        const size_t got = f.read_at(off, buf.data(), want);
        if (got) feed(ins, w, buf.data(), got, off);
        if (got < want) break;
        off += got;
    }
    ins.finish();
    w.state = ins.entry_state();
    return std::move(ins.result());
}

void print_matches(Out& out, const Config& cfg, const Watched& w, const std::vector<inspect::Match>& ms, size_t first,
                   uint64_t line_base) {
    if (first >= ms.size()) return;
    FileStats s;
    s.filename = w.entry.display;
    const auto u8 = w.read_path.u8string();
    s.path_utf8.assign(u8.begin(), u8.end());
    s.encoding = w.utf16 == 1   ? FileStats::Encoding::UTF16LE
                 : w.utf16 == 2 ? FileStats::Encoding::UTF16BE
                                : FileStats::Encoding::UTF8;
    s.has_bom = w.data_start > 0;
    s.data_start = w.data_start;
    s.byte_stats = false; // encoding not checked: decided line by line
    s.insights.enabled = true;
    s.insights.matches.assign(ms.begin() + static_cast<long>(first), ms.end());
    for (auto& m : s.insights.matches) m.line += line_base;
    print_lines(out, s, cfg);
}

std::string read_head(platform::InputFile& f) {
    std::string h(static_cast<size_t>(std::min<uint64_t>(kHeadBytes, f.size())), '\0');
    h.resize(f.read_at(0, h.data(), h.size()));
    return h;
}

// Opens the file, prints its last `tail` selected lines and remembers
// where they end.
// Makes `f` the followed file: where its lines can be read back, its
// encoding from the first bytes.
void attach(Watched& w, std::unique_ptr<platform::InputFile> f) {
    w.file = std::move(f);
    w.read_path = w.file->current_path();
    std::error_code ec;
    w.track_path = !w.read_path.empty() && std::filesystem::exists(w.read_path, ec);
    if (!w.track_path) w.read_path = w.native;
    w.head = read_head(*w.file);
    const auto enc = Analyzer::detect_encoding(reinterpret_cast<const unsigned char*>(w.head.data()), w.head.size());
    w.utf16 = enc.utf16;
    w.data_start = enc.bom_len;
    w.pos = w.data_start;
    w.line = 0;
    w.state = {};
}

// Opens the file, prints its last `tail` selected lines and remembers
// where they end.
bool start(Watched& w, const inspect::Query& q, Out& out, const Config& cfg, uint64_t tail, std::vector<char>& buf) {
    auto file = std::make_unique<platform::InputFile>();
    if (!file->open(w.native)) {
        std::fprintf(stderr, "%s: %s\n", w.entry.display.c_str(), file->describe_error().c_str());
        return false;
    }
    attach(w, std::move(file));
    platform::InputFile& f = *w.file;
    const uint64_t end = last_line_end(f, w, f.size(), buf);

    // Look at the end of the file first and go further back only if it
    // has fewer than `tail` selected lines.
    uint64_t a = end;
    inspect::Result r;
    for (uint64_t window = 1u << 20;; window *= 8) {
        if (tail > 0) a = next_line_start(f, w, align(w, end - std::min<uint64_t>(window, end - w.data_start)), end, buf);
        w.state = {};
        r = inspect_range(f, q, w, a, end, buf, true);
        if (tail == 0 || r.selected >= tail || a == w.data_start) break;
    }
    const uint64_t base = count_lines(f, w, w.data_start, a, buf);
    const size_t n = r.matches.size();
    print_matches(out, cfg, w, r.matches, n > tail ? static_cast<size_t>(n - tail) : 0, base);
    w.pos = end;
    w.line = base + r.lines;
    return true;
}

// Inspects and prints new lines of the open file, at most one buffer
// full. `all`: also a last line without a line break. Returns false if
// there is nothing (complete) to read.
bool read_new(Watched& w, const inspect::Query& q, Out& out, const Config& cfg, std::vector<char>& buf, uint64_t size,
              bool all) {
    if (size <= w.pos) return false;
    platform::InputFile& f = *w.file;
    const size_t want = static_cast<size_t>(std::min<uint64_t>(size - w.pos, buf.size()));
    const size_t got = f.read_at(w.pos, buf.data(), want);
    size_t len = all ? got - got % (w.utf16 ? 2 : 1) : complete_lines(buf.data(), got, w.utf16);
    if (len == 0) {
        // The last line isn't finished yet -- unless it is longer than the
        // whole buffer; then take what is there.
        if (got < buf.size()) return false;
        len = got - got % (w.utf16 ? 2 : 1);
    }
    inspect::ChunkInspector ins(q, w.pos + len);
    ins.set_entry_state(w.state);
    feed(ins, w, buf.data(), len, w.pos);
    ins.finish();
    w.state = ins.entry_state();
    const inspect::Result& r = ins.result();
    print_matches(out, cfg, w, r.matches, 0, w.line);
    w.line += r.lines;
    w.pos += len;
    return true;
}

} // namespace

int follow(const std::vector<InputEntry>& files, const inspect::Query& query, const Config& config, uint64_t tail,
           const std::function<bool()>& tick) {
    // Every selected line is printed: no limit, no groups.
    inspect::Options o = query.options();
    o.max_stored = UINT64_MAX;
    o.groups = false;
    o.timeline = false;
    const inspect::Query q(o);
    Config cfg = config;
    cfg.max_count = UINT64_MAX;
    cfg.query = &q;

    Out out(stdout);
    std::vector<char> buf(kBufBytes);
    std::vector<Watched> watched;
    for (const InputEntry& e : files) {
        Watched w;
        w.entry = e;
        w.native = platform::native_path(e.path);
        if (start(w, q, out, cfg, tail, buf)) watched.push_back(std::move(w));
    }
    out.flush();
    if (watched.empty()) return 2;

    for (;;) {
        if (platform::interrupted()) return 0;
        bool behind = false;
        for (Watched& w : watched) {
            platform::InputFile& f = *w.file;
            const uint64_t size = f.refresh_size();
            if (w.track_path) { // the name may have changed (rotation)
                std::filesystem::path now = f.current_path();
                if (!now.empty()) w.read_path = std::move(now);
            }
            // Shorter than before, or different first bytes: truncated in
            // place or rewritten. Start over.
            const std::string head = read_head(f);
            const size_t same = std::min(head.size(), w.head.size());
            if (size < w.pos || head.compare(0, same, w.head, 0, same) != 0) {
                std::fprintf(stderr, "%s: file was truncated or replaced; reading it from the start\n",
                             w.entry.display.c_str());
                attach(w, std::move(w.file));
                behind = true;
                continue;
            } else if (head.size() > w.head.size()) {
                w.head = head;
            }
            if (read_new(w, q, out, cfg, buf, size, false) && w.pos < size) {
                behind = true;
                continue;
            }
            // Log rotation by renaming: another file has the name now.
            // The old one is read to its end (above); then follow the new one.
            auto next = std::make_unique<platform::InputFile>();
            if (!next->open(w.native)) {
                if (!w.unavailable) {
                    std::fprintf(stderr, "%s: can't be opened right now (%s); still watching\n",
                                 w.entry.display.c_str(), next->describe_error().c_str());
                }
                w.unavailable = true;
                continue;
            }
            w.unavailable = false;
            const auto a = f.identity(), b = next->identity();
            const bool other = (a.first || a.second) && (b.first || b.second)
                                   ? a != b
                                   : next->size() < w.pos || read_head(*next).compare(0, same, w.head, 0, same) != 0;
            if (!other) continue;
            while (read_new(w, q, out, cfg, buf, f.refresh_size(), true)) {
            } // the rest, also a last line without a line break
            std::fprintf(stderr, "%s: file was rotated; following the new file\n", w.entry.display.c_str());
            attach(w, std::move(next));
            behind = true;
        }
        out.flush();
        if (!behind) {
            if (tick && tick()) {
                // The input has ended: print the rest, also a last line without a line break.
                for (Watched& w : watched) {
                    while (read_new(w, q, out, cfg, buf, w.file->refresh_size(), true)) {
                    }
                }
                out.flush();
                return 0;
            }
            platform::sleep_ms(250);
        }
    }
}

} // namespace fastlog::cli
