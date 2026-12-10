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
    auto u8 = p.u8string(); // u8string doesn't throw on weird chars, string() does on windows
    return std::string(u8.begin(), u8.end());
}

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

// below 4MB splitting isn't worth it
constexpr uint64_t kSplitThresholdBytes = 4ull * 1024 * 1024;

constexpr size_t kKeepGroups = 500;

constexpr size_t kHeadBytes = 4096;

// ~4 chunks per thread, capped both ways. chunk results are held until the
// earlier chunks are done, so they have to stay small
constexpr uint64_t kMaxChunkBytes = 64ull * 1024 * 1024;
constexpr uint64_t kLineChunkBytes = 8ull * 1024 * 1024;

size_t compute_chunk_count(uint64_t content_size, unsigned num_threads) noexcept {
    constexpr size_t kChunksPerThreadTarget = 4;
    uint64_t desired = static_cast<uint64_t>(num_threads) * kChunksPerThreadTarget;
    uint64_t by_size = std::max<uint64_t>(1, content_size / kSplitThresholdBytes);
    uint64_t count = std::min(desired, by_size);
    count = std::max(count, (content_size + kMaxChunkBytes - 1) / kMaxChunkBytes);
    return static_cast<size_t>(count);
}

enum class TextMode { Bytes, Utf16LE, Utf16BE };

struct Detected {
    TextMode mode = TextMode::Bytes;
    size_t bom_len = 0;
};

// no BOM: guess utf-16 from where the NULs are (LE = odd bytes)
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

// false on read error. if prefilled > begin, buf already holds [0, prefilled)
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
            if (byte_stats) kernel::scan(buf, got, r, st);
            if (ins) ins->feed(buf, got, off);
        }
        off += got;
        if (got < want) break; // shrunk under us, or read error
    }
    if (byte_stats) kernel::finish(r, st);
    if (ins) ins->finish();
    return f.error() == 0;
}

// hand the inspector the 64K before the chunk so it knows if we're mid stacktrace
void seed_chunk(InputFile& f, uint64_t data_start, uint64_t begin, inspect::ChunkInspector& ins) {
    constexpr uint64_t kSeedBytes = 64 * 1024;
    if (begin <= data_start) return;
    const uint64_t from = begin - std::min<uint64_t>(kSeedBytes, begin - data_start);
    std::vector<char> w(static_cast<size_t>(begin - from));
    const size_t got = f.read_at(from, w.data(), w.size());
    if (got == w.size()) ins.seed(w.data(), got, from == data_start);
}

// end of the last complete line in [begin, end), or begin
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

// file NAMES only, never paths (C:\v1.0\LICENSE would break otherwise).
// app.log.1, app.log.3.gz and friends count too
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
        result.status = FileStats::Status::OpenFailed;
        result.error_message = f.describe_error();
        return result;
    }

    const uint64_t size = f.size();
    result.total_bytes = size;
    if (opt.cancel && opt.cancel->load()) {
        result.status = FileStats::Status::ReadFailed;
        result.error_message = "stopped";
        return result;
    }
    if (size == 0) {
        if (query) {
            result.insights.enabled = true;
            if (opt.entry) result.insights.end_entry = *opt.entry;
        }
        return result;
    }

    // first block. for small files that's all the IO we ever do
    char* buf = thread_read_buffer();
    const size_t first = f.read_at(0, buf, static_cast<size_t>(std::min<uint64_t>(size, kReadBlockBytes)));
    if (first == 0 && f.error()) {
        result.status = FileStats::Status::ReadFailed;
        result.error_message = f.describe_error();
        return result;
    }
    result.head_len = static_cast<uint32_t>(std::min<size_t>(first, kHeadBytes));
    result.head_hash = head_hash(buf, result.head_len);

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
        if (opt.progress) *opt.progress += end - begin;
    } else {
        // big file: newline-snapped chunks on the pool, per-chunk results just add up.
        // chunks that keep lines are smaller and fewer run ahead (that's what eats RAM)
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

        // parts go to merger in order and get freed right away. a task waits if it's
        // window_chunks ahead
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
        std::mutex mu;
        std::mutex emit_mu; // whoever is handing parts over
        std::condition_variable cv;
        size_t next = 0;
        std::atomic<bool> stop_store{false};
        // reuse handles, opening one per chunk is slow (AV scanners...)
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
        // only one thread hands over at a time, the other one rechecks before leaving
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

        // don't use buf after this, chunk tasks on this thread reuse it
        pool.parallel_for(n, [&](size_t i) {
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return i < next + window_chunks; });
            }
            Part p;
            const uint64_t a = bounds[i], b = bounds[i + 1];
            if (opt.cancel && opt.cancel->load()) {
                p.ok = false;
                p.error = "stopped";
            } else if (b > a) try {
                // one handle per chunk, sync handles serialize all IO on windows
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
                if (opt.progress) *opt.progress += b - a;
            } catch (const std::exception& e) {
                // mark it ready anyway or everything after it hangs forever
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

    uint64_t non_ascii_chars = scan.non_ascii_chars;
    if (det.mode == TextMode::Utf16LE) {
        result.encoding = FileStats::Encoding::UTF16LE;
    } else if (det.mode == TextMode::Utf16BE) {
        result.encoding = FileStats::Encoding::UTF16BE;
    } else if (scan.non_ascii_chars == 0) {
        result.encoding = FileStats::Encoding::ASCII;
    } else if (scan.invalid_sequences == 0) {
        result.encoding = FileStats::Encoding::UTF8;
        non_ascii_chars = scan.non_ascii_chars - scan.utf8_continuation; // chars, not bytes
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

std::vector<FileStats> Analyzer::analyze_files(const std::vector<InputEntry>& files, ThreadPool& pool,
                                               const inspect::Query* query, bool byte_stats) {
    AnalyzeOptions o;
    o.query = query;
    o.byte_stats = byte_stats;
    return analyze_files(files, pool, o);
}

std::vector<FileStats> Analyzer::analyze_files(const std::vector<InputEntry>& files, ThreadPool& pool,
                                               const AnalyzeOptions& opt) {
    // don't nest parallel_for in parallel_for (had n^2 threads once, never again):
    //  - big files one at a time, biggest first, each one chunked over the whole pool
    //  - small files: one flat parallel_for, biggest first
    // a small file that grew since listing nests anyway, that's fine, waiting pool
    // threads help out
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
