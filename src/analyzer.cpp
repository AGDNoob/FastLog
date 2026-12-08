#include "analyzer.hpp"
#include "kernel/chunking.hpp"
#include "kernel/dispatch.hpp"
#include "kernel/utf16.hpp"
#include "inspect/inspector.hpp"
#include "io/gzip.hpp"
#include "io/temp_files.hpp"
#include "platform/platform.hpp"
#include "pool.hpp"
#include "read_buffer.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>

namespace fastlog {

namespace fs = std::filesystem;
using platform::InputFile;
using platform::kReadBlockBytes;

namespace {

std::string to_utf8(const fs::path& p) {
    auto u8 = p.u8string(); // never throws for unrepresentable chars, unlike string() on Windows
    return std::string(u8.begin(), u8.end());
}

// ---------------------------------------------------------------------------
// Which files count as text in a directory scan
// ---------------------------------------------------------------------------

// Single shared table, used identically on Windows and Linux.
constexpr const char* kTextExtensions[] = {
    ".txt", ".log", ".csv", ".json", ".jsonl", ".xml", ".yaml", ".yml",
    ".md", ".markdown", ".ini", ".cfg", ".conf", ".config",
    ".tsv", ".ndjson", ".sql", ".sh", ".bash", ".ps1", ".bat", ".cmd",
    ".py", ".js", ".ts", ".cpp", ".c", ".h", ".hpp", ".java", ".cs",
    ".html", ".htm", ".css", ".scss", ".sass", ".less",
};

bool extension_is_known_text(std::string ext) {
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const char* known : kTextExtensions) {
        if (ext == known) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Scheduling constants
// ---------------------------------------------------------------------------

// Below 4 MB, splitting a file costs more (boundary search, task overhead)
// than it saves. Also the line between "large" and "small" files in
// analyze_files.
constexpr uint64_t kSplitThresholdBytes = 4ull * 1024 * 1024;

// Error/warning groups kept per file (most frequent first).
constexpr size_t kKeepGroups = 500;

// Bytes hashed for FileStats::head_hash.
constexpr size_t kHeadBytes = 4096;

// ~4 chunks per thread (slack for uneven chunks), but never below
// kSplitThresholdBytes per chunk, and never above kMaxChunkBytes: the
// results of a chunk (its selected lines) are held until the chunks
// before it are done, so they must stay small even for a huge file.
constexpr uint64_t kMaxChunkBytes = 64ull * 1024 * 1024;
// The same for chunks that store lines (see analyze_file).
constexpr uint64_t kLineChunkBytes = 8ull * 1024 * 1024;

size_t compute_chunk_count(uint64_t content_size, unsigned num_threads) noexcept {
    constexpr size_t kChunksPerThreadTarget = 4;
    uint64_t desired = static_cast<uint64_t>(num_threads) * kChunksPerThreadTarget;
    uint64_t by_size = std::max<uint64_t>(1, content_size / kSplitThresholdBytes);
    uint64_t count = std::min(desired, by_size);
    count = std::max(count, (content_size + kMaxChunkBytes - 1) / kMaxChunkBytes);
    return static_cast<size_t>(count);
}

// ---------------------------------------------------------------------------
// Encoding detection
// ---------------------------------------------------------------------------

enum class TextMode { Bytes, Utf16LE, Utf16BE };

struct Detected {
    TextMode mode = TextMode::Bytes;
    size_t bom_len = 0;
};

// BOM first; without one, UTF-16 is recognized by its NUL-byte pattern:
// mostly-ASCII UTF-16 LE has a zero in (nearly) every odd byte and almost
// none in even ones (BE: the reverse). Plain 8-bit text has no NULs at all.
Detected sniff_encoding(const unsigned char* p, size_t n) noexcept {
    if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) return {TextMode::Bytes, 3};
    if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) return {TextMode::Utf16LE, 2};
    if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) return {TextMode::Utf16BE, 2};

    size_t pairs = std::min<size_t>(n, 4096) / 2;
    if (pairs < 4) return {};
    size_t zero_even = 0, zero_odd = 0;
    for (size_t i = 0; i < pairs; ++i) {
        zero_even += (p[2 * i] == 0);
        zero_odd += (p[2 * i + 1] == 0);
    }
    if (zero_odd * 10 >= pairs * 7 && zero_even * 20 < pairs) return {TextMode::Utf16LE, 0};
    if (zero_even * 10 >= pairs * 7 && zero_odd * 20 < pairs) return {TextMode::Utf16BE, 0};
    return {};
}

// ---------------------------------------------------------------------------
// Range scanning
// ---------------------------------------------------------------------------

// Scans file bytes [begin, end) as one stream, reading kReadBlockBytes at a
// time into `buf`. If `prefilled` > begin, `buf` already holds file bytes
// [0, prefilled), so the first block isn't read twice. Returns false on a
// read error (f.error() says which).
bool scan_byte_range(InputFile& f, uint64_t begin, uint64_t end, char* buf, size_t prefilled,
                     kernel::ScanResult& r, inspect::ChunkInspector* ins, bool byte_stats) {
    kernel::ScanState st;
    uint64_t off = begin;
    if (prefilled > begin) {
        uint64_t stop = std::min<uint64_t>(prefilled, end);
        if (byte_stats) kernel::scan(buf + begin, static_cast<size_t>(stop - begin), r, st);
        if (ins) ins->feed(buf + begin, static_cast<size_t>(stop - begin), begin);
        off = stop;
    }
    while (off < end) {
        size_t want = static_cast<size_t>(std::min<uint64_t>(kReadBlockBytes, end - off));
        size_t got = f.read_at(off, buf, want);
        if (got) {
            // Same block, still in cache: statistics, then line analysis.
            if (byte_stats) kernel::scan(buf, got, r, st);
            if (ins) ins->feed(buf, got, off);
        }
        off += got;
        if (got < want) break; // file shrank, or read error
    }
    if (byte_stats) kernel::finish(r, st);
    if (ins) ins->finish();
    return f.error() == 0;
}

// The lines before `begin` decide whether a chunk starts inside an entry
// (stack trace) and which time its first lines have: hand the chunk's
// inspector the last 64 KB before it.
void seed_chunk(InputFile& f, uint64_t data_start, uint64_t begin, inspect::ChunkInspector& ins) {
    constexpr uint64_t kSeedBytes = 64 * 1024;
    if (begin <= data_start) return;
    const uint64_t from = begin - std::min<uint64_t>(kSeedBytes, begin - data_start);
    std::vector<char> w(static_cast<size_t>(begin - from));
    const size_t got = f.read_at(from, w.data(), w.size());
    if (got == w.size()) ins.seed(w.data(), got, from == data_start);
}

// End of the last complete line in [begin, end): the offset just after
// its line break, or `begin` if there is none. UTF-16 code units start at
// data_start + 2k.
uint64_t last_line_end(InputFile& f, uint64_t begin, uint64_t end, TextMode mode, uint64_t data_start) {
    const bool utf16 = mode != TextMode::Bytes;
    if (utf16 && (end - data_start) % 2) --end;
    std::vector<char> w(64 * 1024);
    uint64_t hi = end;
    while (hi > begin) {
        const uint64_t lo = hi - std::min<uint64_t>(w.size(), hi - begin);
        const size_t want = static_cast<size_t>(hi - lo);
        if (f.read_at(lo, w.data(), want) != want) return begin;
        if (!utf16) {
            for (size_t i = want; i > 0; --i) {
                if (w[i - 1] == '\n') return lo + i;
            }
        } else {
            for (size_t i = want; i >= 2; i -= 2) {
                const auto x = static_cast<unsigned char>(w[i - 2]), y = static_cast<unsigned char>(w[i - 1]);
                if (mode == TextMode::Utf16LE ? (x == 0x0A && y == 0) : (x == 0 && y == 0x0A)) return lo + i;
            }
        }
        hi = lo;
    }
    return begin;
}

bool scan_utf16_range(InputFile& f, uint64_t begin, uint64_t end, bool big_endian, char* buf, size_t prefilled,
                      kernel::ScanResult& r, inspect::ChunkInspector* ins) {
    kernel::utf16::State st;
    uint64_t off = begin;
    auto* ubuf = reinterpret_cast<const unsigned char*>(buf);
    if (prefilled > begin) {
        uint64_t stop = std::min<uint64_t>(prefilled, end);
        kernel::utf16::scan(ubuf + begin, static_cast<size_t>(stop - begin), big_endian, r, st);
        if (ins) ins->feed_utf16(ubuf + begin, static_cast<size_t>(stop - begin), big_endian, begin);
        off = stop;
    }
    while (off < end) {
        size_t want = static_cast<size_t>(std::min<uint64_t>(kReadBlockBytes, end - off));
        size_t got = f.read_at(off, buf, want);
        if (got) {
            kernel::utf16::scan(ubuf, got, big_endian, r, st);
            if (ins) ins->feed_utf16(ubuf, got, big_endian, off);
        }
        off += got;
        if (got < want) break;
    }
    kernel::utf16::finish(r, st);
    if (ins) ins->finish();
    return f.error() == 0;
}

} // anonymous namespace

// Extension-less names (LICENSE, Makefile) and dotfiles (.gitignore)
// are accepted on both platforms; otherwise the extension must be known.
// Only ever called with a file NAME, never a path, so a dot in a
// parent directory ("C:\v1.0\LICENSE") can't be taken for an extension.
// Rotated and compressed logs count as what they were: "app.log.1",
// "app.log.2024-05-01", "app.log.3.gz", "syslog.2.gz".
bool is_text_file_name(const std::string& filename) {
    std::string name = filename;
    for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (name.size() > 3 && name.compare(name.size() - 3, 3, ".gz") == 0) name.resize(name.size() - 3);
    for (;;) {
        const size_t dot = name.rfind('.');
        if (dot == std::string::npos || dot == 0) return true;
        const std::string ext = name.substr(dot + 1);
        const bool rotation = !ext.empty() && ext.find_first_not_of("0123456789-_") == std::string::npos;
        if (!rotation) return extension_is_known_text(name.substr(dot));
        name.resize(dot);
    }
}

// ===========================================================================
// analyze_file
// ===========================================================================

uint64_t head_hash(const char* p, size_t n) noexcept {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= static_cast<unsigned char>(p[i]);
        h *= 1099511628211ull;
    }
    return h;
}

FileStats Analyzer::analyze_file(const fs::path& filepath, ThreadPool& pool, const inspect::Query* query,
                                 bool byte_stats) {
    AnalyzeOptions o;
    o.query = query;
    o.byte_stats = byte_stats;
    return analyze_file(filepath, pool, o);
}

FileStats Analyzer::analyze_file(const fs::path& filepath, ThreadPool& pool, const AnalyzeOptions& opt) {
    const inspect::Query* query = opt.query;
    const bool byte_stats = opt.byte_stats;
    FileStats result;
    result.filename = to_utf8(filepath.filename());
    result.path_utf8 = to_utf8(filepath);
    result.source_path_utf8 = result.path_utf8;
    result.byte_stats = byte_stats;

    const fs::path os_path = platform::native_path(filepath);
    InputFile f;
    if (!f.open(os_path)) {
        // An unreadable file is an error, not a silently empty result.
        result.status = FileStats::Status::OpenFailed;
        result.error_message = f.describe_error();
        return result;
    }

    const uint64_t size = f.size();
    result.total_bytes = size;
    if (size == 0) {
        if (query) {
            result.insights.enabled = true;
            if (opt.entry) result.insights.end_entry = *opt.entry;
        }
        return result;
    }

    // First block: needed anyway, and enough for BOM / UTF-16 detection.
    // For files up to 1 MiB (the vast majority in a directory scan) this
    // single read is the only I/O.
    char* buf = thread_read_buffer();
    const size_t first = f.read_at(0, buf, static_cast<size_t>(std::min<uint64_t>(size, kReadBlockBytes)));
    if (first == 0 && f.error()) {
        result.status = FileStats::Status::ReadFailed;
        result.error_message = f.describe_error();
        return result;
    }
    result.head_len = static_cast<uint32_t>(std::min<size_t>(first, kHeadBytes));
    result.head_hash = head_hash(buf, result.head_len);

    // gzip: decompress into the temp directory and analyze that copy.
    if (first >= 2 && static_cast<unsigned char>(buf[0]) == 0x1F && static_cast<unsigned char>(buf[1]) == 0x8B) {
        if (opt.from > 0) {
            result.status = FileStats::Status::ReadFailed;
            result.error_message = "a compressed file can't be continued";
            return result;
        }
        f.close();
        const fs::path tmp = io::new_temp_file(".log");
        std::string err;
        if (!io::gunzip_file(filepath, tmp, err)) {
            io::remove_temp_file(tmp);
            result.status = FileStats::Status::ReadFailed;
            result.error_message = "gzip: " + err;
            return result;
        }
        FileStats inner = analyze_file(tmp, pool, opt);
        inner.filename = result.filename;
        inner.source_path_utf8 = result.path_utf8;
        inner.compressed_bytes = size;
        inner.head_hash = result.head_hash;
        inner.head_len = result.head_len;
        return inner;
    }

    const Detected det = sniff_encoding(reinterpret_cast<const unsigned char*>(buf), first);
    result.has_bom = det.bom_len > 0;
    result.data_start = det.bom_len;

    const uint64_t begin = std::max<uint64_t>(opt.from, det.bom_len);
    const uint64_t end = opt.complete_lines ? last_line_end(f, begin, size, det.mode, det.bom_len) : size;
    result.analyzed_end = std::max(begin, end);
    if (opt.sink) opt.sink->begin(result.path_utf8, det.bom_len, det.mode == TextMode::Utf16LE ? 1 : det.mode == TextMode::Utf16BE ? 2 : 0);

    kernel::ScanResult scan;
    bool ok = true;
    std::string error;
    const uint64_t max_stored = query ? query->options().max_stored : 0;
    inspect::ResultMerger merger(max_stored, opt.sink);

    if (end <= begin) {
        // Nothing (new) to analyze.
        if (query) {
            inspect::Result r;
            r.enabled = true;
            r.pos_unit = inspect::position_unit(size);
            if (opt.entry) r.end_entry = *opt.entry;
            merger.add(std::move(r));
        }
    } else if (det.mode != TextMode::Bytes || end - begin < kSplitThresholdBytes || pool.size() <= 1) {
        std::unique_ptr<inspect::ChunkInspector> ins;
        if (query) {
            ins = std::make_unique<inspect::ChunkInspector>(*query, size);
            ins->set_sink(opt.sink);
            if (opt.entry) ins->set_entry_state(*opt.entry);
            else if (begin > det.bom_len && det.mode == TextMode::Bytes) seed_chunk(f, det.bom_len, begin, *ins);
        }
        if (det.mode != TextMode::Bytes) {
            ok = scan_utf16_range(f, begin, end, det.mode == TextMode::Utf16BE, buf, first, scan, ins.get());
        } else {
            ok = scan_byte_range(f, begin, end, buf, first, scan, ins.get(), byte_stats);
        }
        if (ins) merger.add(std::move(ins->result()));
    } else {
        // Large file: split [begin, end) into newline-snapped chunks (every
        // chunk holds only complete lines, so per-chunk results simply add
        // up) and scan them on the pool. Boundaries are found by reading a
        // small window at each nominal split point.
        // Chunks whose results hold lines (to print or to keep) are smaller,
        // and fewer of them run ahead of the one handed over next: their
        // results are what takes memory while the file is analyzed.
        const bool holds_lines = query && (opt.sink || query->options().max_stored > 0);
        size_t chunk_count = compute_chunk_count(end - begin, pool.size());
        if (holds_lines) {
            chunk_count = std::max<size_t>(chunk_count, static_cast<size_t>((end - begin + kLineChunkBytes - 1) / kLineChunkBytes));
        }
        std::vector<char> window(64 * 1024);
        auto bounds = kernel::compute_chunk_bounds(begin, end, chunk_count, [&](uint64_t from) -> uint64_t {
            for (uint64_t off = from; off < end;) {
                size_t got = f.read_at(off, window.data(),
                                       static_cast<size_t>(std::min<uint64_t>(window.size(), end - off)));
                if (got == 0) return end;
                if (const void* p = std::memchr(window.data(), '\n', got)) {
                    return off + static_cast<uint64_t>(static_cast<const char*>(p) - window.data()) + 1;
                }
                off += got;
            }
            return end;
        });

        // Chunks are handed to `merger` in file order as soon as the ones
        // before them are done, and freed: what is held at any time is the
        // results of at most `window_chunks` chunks, however large the
        // file. A chunk task waits before it starts if it is that far ahead.
        struct Part {
            kernel::ScanResult r;
            bool ok = true;
            bool ready = false;
            std::string error;
            inspect::Result insights;
        };
        const size_t n = bounds.size() - 1;
        const size_t window_chunks = holds_lines ? std::max<size_t>(4, pool.size() + pool.size() / 2)
                                                 : std::max<size_t>(8, static_cast<size_t>(pool.size()) * 4);
        std::vector<Part> parts(n);
        std::mutex mu;               // parts[].ready, next
        std::mutex emit_mu;          // held by the thread handing parts to `merger`
        std::condition_variable cv;  // `next` advanced
        size_t next = 0;
        std::atomic<bool> stop_store{false};
        // Opened handles not in use, for the next chunk: opening the file
        // for every chunk costs time (virus scanners look at every open).
        std::mutex files_mu;
        std::vector<std::unique_ptr<InputFile>> idle_files;

        auto emit = [&](Part& p) {
            scan.merge(p.r);
            if (!p.ok && ok) {
                ok = false;
                error = p.error;
            }
            if (query) {
                merger.add(std::move(p.insights));
                if (merger.storage_full()) stop_store.store(true, std::memory_order_relaxed);
            }
        };
        // Hands over every part that is next in order. Only one thread at a
        // time does; one that finds another at it leaves, and that one
        // looks again before it stops, so no ready part is left behind.
        auto drain = [&] {
            for (;;) {
                if (!emit_mu.try_lock()) return;
                for (;;) {
                    Part p;
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        if (next >= n || !parts[next].ready) break;
                        p = std::move(parts[next]);
                        parts[next] = Part();
                    }
                    emit(p);
                    {
                        std::lock_guard<std::mutex> lk(mu);
                        ++next;
                    }
                    cv.notify_all();
                }
                emit_mu.unlock();
                std::lock_guard<std::mutex> lk(mu);
                if (next >= n || !parts[next].ready) return;
            }
        };

        // `buf` is not used past this point -- the calling thread runs
        // chunk tasks too, and they reuse its thread-local buffer.
        pool.parallel_for(n, [&](size_t i) {
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return i < next + window_chunks; });
            }
            Part p;
            const uint64_t a = bounds[i], b = bounds[i + 1];
            if (b > a) try {
                // Own handle per running chunk: a synchronous Windows handle
                // serializes all I/O issued through it, which would defeat the point.
                std::unique_ptr<InputFile> file;
                {
                    std::lock_guard<std::mutex> lk(files_mu);
                    if (!idle_files.empty()) {
                        file = std::move(idle_files.back());
                        idle_files.pop_back();
                    }
                }
                bool opened = true;
                if (!file) {
                    file = std::make_unique<InputFile>();
                    opened = file->open(os_path);
                }
                InputFile& cf = *file;
                std::unique_ptr<inspect::ChunkInspector> ins;
                if (query) {
                    ins = std::make_unique<inspect::ChunkInspector>(*query, size);
                    ins->set_stop(&stop_store);
                }
                if (opened && ins) {
                    if (i == 0 && opt.entry) ins->set_entry_state(*opt.entry);
                    else if (a > det.bom_len && !query->sparse()) seed_chunk(cf, det.bom_len, a, *ins);
                }
                if (!opened || !scan_byte_range(cf, a, b, thread_read_buffer(), 0, p.r, ins.get(), byte_stats)) {
                    p.ok = false;
                    p.error = cf.describe_error();
                }
                if (ins) p.insights = std::move(ins->result());
                if (p.ok) {
                    std::lock_guard<std::mutex> lk(files_mu);
                    idle_files.push_back(std::move(file));
                }
            } catch (const std::exception& e) {
                // Must still be marked ready, or the chunks after it wait forever.
                p = Part();
                p.ok = false;
                p.error = e.what();
            }
            {
                std::lock_guard<std::mutex> lk(mu);
                p.ready = true;
                parts[i] = std::move(p);
            }
            drain();
        });
        drain();
    }
    if (query) result.insights = merger.finish(opt.keep_groups);

    if (!ok) {
        result.status = FileStats::Status::ReadFailed;
        result.error_message = error.empty() ? f.describe_error() : error;
        return result;
    }

    // Encoding: BOM/UTF-16 decided above; for 8-bit text, the validator
    // decides between ASCII, UTF-8, and "some 8-bit code page".
    uint64_t non_ascii_chars = scan.non_ascii_chars;
    if (det.mode == TextMode::Utf16LE) {
        result.encoding = FileStats::Encoding::UTF16LE;
    } else if (det.mode == TextMode::Utf16BE) {
        result.encoding = FileStats::Encoding::UTF16BE;
    } else if (scan.non_ascii_chars == 0) {
        result.encoding = FileStats::Encoding::ASCII;
    } else if (scan.invalid_sequences == 0) {
        result.encoding = FileStats::Encoding::UTF8;
        non_ascii_chars = scan.non_ascii_chars - scan.utf8_continuation; // characters, not bytes
    } else {
        result.encoding = FileStats::Encoding::EightBit;
    }

    result.stats.delimiters = scan.delimiters;
    result.stats.ascii_chars = scan.ascii_chars;
    result.stats.non_ascii_chars = non_ascii_chars;
    result.stats.invalid_sequences = scan.invalid_sequences;
    result.stats.crlf_count = scan.crlf_count;
    result.stats.lf_count = scan.lf_count;
    result.stats.lines = scan.lines;
    result.stats.empty_lines = scan.empty_lines;
    result.stats.line_length_sum = scan.line_length_sum;
    result.stats.max_line_length = scan.max_line_length;
    if (!byte_stats && query) result.stats.lines = result.insights.lines;
    return result;
}

std::vector<InputEntry> Analyzer::list_directory(const fs::path& dirpath, bool recursive,
                                                 const std::string& display_prefix) {
    return platform::list_directory(dirpath, recursive, display_prefix);
}

// ===========================================================================
// Many files
// ===========================================================================

std::vector<FileStats> Analyzer::analyze_files(const std::vector<InputEntry>& files, ThreadPool& pool,
                                               const inspect::Query* query, bool byte_stats) {
    AnalyzeOptions o;
    o.query = query;
    o.byte_stats = byte_stats;
    return analyze_files(files, pool, o);
}

std::vector<FileStats> Analyzer::analyze_files(const std::vector<InputEntry>& files, ThreadPool& pool,
                                               const AnalyzeOptions& opt) {
    // File- and intra-file parallelism are combined WITHOUT nesting one
    // parallel_for inside another (the pre-rewrite per-file std::thread
    // spawn inside a threaded directory scan caused num_threads^2
    // thread blowup):
    //   - Large files (>= kSplitThresholdBytes) run one at a time, biggest
    //     first, each saturating the pool through its own chunking.
    //   - Small files never chunk, so they all go through ONE flat
    //     parallel_for, biggest first (LPT scheduling).
    // Should a "small" file have grown past the threshold since listing,
    // its analyze_file call nests a parallel_for inside a task -- safe,
    // because a waiting ThreadPool thread helps drain the queue.
    std::vector<FileStats> results(files.size());
    std::vector<size_t> large_idx, small_idx;
    for (size_t i = 0; i < files.size(); ++i) {
        (files[i].size >= kSplitThresholdBytes ? large_idx : small_idx).push_back(i);
    }
    auto by_size_desc = [&](size_t a, size_t b) { return files[a].size > files[b].size; };
    std::sort(large_idx.begin(), large_idx.end(), by_size_desc);
    std::sort(small_idx.begin(), small_idx.end(), by_size_desc);

    for (size_t idx : large_idx) results[idx] = analyze_file(files[idx].path, pool, opt);
    pool.parallel_for(small_idx.size(), [&](size_t i) {
        size_t idx = small_idx[i];
        results[idx] = analyze_file(files[idx].path, pool, opt);
    });

    for (size_t i = 0; i < files.size(); ++i) results[i].filename = files[i].display;
    return results;
}

std::vector<FileStats> Analyzer::analyze_directory(const fs::path& dirpath, bool recursive, ThreadPool& pool,
                                                   const inspect::Query* query) {
    return analyze_files(list_directory(dirpath, recursive), pool, query);
}

Analyzer::TextEncoding Analyzer::detect_encoding(const unsigned char* p, size_t n) noexcept {
    const Detected d = sniff_encoding(p, n);
    return {d.mode == TextMode::Utf16LE ? 1 : d.mode == TextMode::Utf16BE ? 2 : 0, d.bom_len};
}

AggregateStats Analyzer::aggregate(const std::vector<FileStats>& file_stats) noexcept {
    AggregateStats agg;
    for (const auto& fs : file_stats) agg.add(fs);
    return agg;
}

} // namespace fastlog
