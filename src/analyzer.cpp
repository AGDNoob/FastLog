#include "analyzer.hpp"
#include "io.hpp"
#include "kernel/chunking.hpp"
#include "kernel/dispatch.hpp"
#include "kernel/utf16.hpp"
#include "pool.hpp"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <cwchar>

#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
#endif

namespace fastlog {

namespace fs = std::filesystem;

namespace {

std::string to_utf8(const fs::path& p) {
    auto u8 = p.u8string(); // never throws for unrepresentable chars, unlike string() on Windows
    return std::string(u8.begin(), u8.end());
}

#ifdef _WIN32
std::string to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}
#endif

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

// Extension-less names (LICENSE, Makefile) and dotfiles (.gitignore)
// are accepted on both platforms; otherwise the extension must be known.
bool looks_like_text_file(const std::string& filename) {
    size_t dot = filename.rfind('.');
    if (dot == std::string::npos || dot == 0) return true;
    return extension_is_known_text(filename.substr(dot));
}

#ifdef _WIN32
// Looks at the file NAME only, never the accumulated path, so a dot in
// a parent directory ("C:\v1.0\LICENSE") isn't taken for an extension.
bool looks_like_text_file(const wchar_t* filename) {
    const wchar_t* dot = std::wcsrchr(filename, L'.');
    if (!dot || dot == filename) return true;
    std::string ext;
    for (const wchar_t* p = dot; *p; ++p) ext += (*p <= 0x7F) ? static_cast<char>(*p) : '\xFF';
    return extension_is_known_text(ext);
}
#endif

// ---------------------------------------------------------------------------
// Scheduling constants
// ---------------------------------------------------------------------------

// Below 4 MB, splitting a file costs more (boundary search, task overhead)
// than it saves. Also the line between "large" and "small" files in
// analyze_files.
constexpr uint64_t kSplitThresholdBytes = 4ull * 1024 * 1024;

// ~4 chunks per thread (slack for uneven chunks), but never below
// kSplitThresholdBytes per chunk.
size_t compute_chunk_count(uint64_t content_size, unsigned num_threads) noexcept {
    constexpr size_t kChunksPerThreadTarget = 4;
    uint64_t desired = static_cast<uint64_t>(num_threads) * kChunksPerThreadTarget;
    uint64_t by_size = std::max<uint64_t>(1, content_size / kSplitThresholdBytes);
    return static_cast<size_t>(std::min(desired, by_size));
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
Detected detect_encoding(const unsigned char* p, size_t n) noexcept {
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
                     kernel::ScanResult& r) {
    kernel::ScanState st;
    uint64_t off = begin;
    if (prefilled > begin) {
        uint64_t stop = std::min<uint64_t>(prefilled, end);
        kernel::scan(buf + begin, static_cast<size_t>(stop - begin), r, st);
        off = stop;
    }
    while (off < end) {
        size_t want = static_cast<size_t>(std::min<uint64_t>(kReadBlockBytes, end - off));
        size_t got = f.read_at(off, buf, want);
        if (got) kernel::scan(buf, got, r, st);
        off += got;
        if (got < want) break; // file shrank, or read error
    }
    kernel::finish(r, st);
    return f.error() == 0;
}

bool scan_utf16_range(InputFile& f, uint64_t begin, uint64_t end, bool big_endian, char* buf, size_t prefilled,
                      kernel::ScanResult& r) {
    kernel::utf16::State st;
    uint64_t off = begin;
    auto* ubuf = reinterpret_cast<const unsigned char*>(buf);
    if (prefilled > begin) {
        uint64_t stop = std::min<uint64_t>(prefilled, end);
        kernel::utf16::scan(ubuf + begin, static_cast<size_t>(stop - begin), big_endian, r, st);
        off = stop;
    }
    while (off < end) {
        size_t want = static_cast<size_t>(std::min<uint64_t>(kReadBlockBytes, end - off));
        size_t got = f.read_at(off, buf, want);
        if (got) kernel::utf16::scan(ubuf, got, big_endian, r, st);
        off += got;
        if (got < want) break;
    }
    kernel::utf16::finish(r, st);
    return f.error() == 0;
}

} // anonymous namespace

// ===========================================================================
// analyze_file
// ===========================================================================

FileStats Analyzer::analyze_file(const fs::path& filepath, ThreadPool& pool) {
    FileStats result;
    result.filename = to_utf8(filepath.filename());

    const fs::path os_path = native_long_path(filepath);
    InputFile f;
    if (!f.open(os_path)) {
        // An unreadable file is an error, not a silently empty result.
        result.status = FileStats::Status::OpenFailed;
        result.error_message = f.describe_error();
        return result;
    }

    const uint64_t size = f.size();
    result.total_bytes = size;
    if (size == 0) return result;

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

    const Detected det = detect_encoding(reinterpret_cast<const unsigned char*>(buf), first);
    result.has_bom = det.bom_len > 0;

    kernel::ScanResult scan;
    bool ok = true;
    std::string error;

    if (det.mode != TextMode::Bytes) {
        ok = scan_utf16_range(f, det.bom_len, size, det.mode == TextMode::Utf16BE, buf, first, scan);
    } else if (size - det.bom_len < kSplitThresholdBytes || pool.size() <= 1) {
        ok = scan_byte_range(f, det.bom_len, size, buf, first, scan);
    } else {
        // Large file: split [bom_len, size) into newline-snapped chunks
        // (every chunk holds only complete lines, so per-chunk results
        // simply add up) and scan them on the pool. Boundaries are found
        // by reading a small window at each nominal split point.
        const size_t chunk_count = compute_chunk_count(size - det.bom_len, pool.size());
        std::vector<char> window(64 * 1024);
        auto bounds = kernel::compute_chunk_bounds(det.bom_len, size, chunk_count, [&](uint64_t from) -> uint64_t {
            for (uint64_t off = from; off < size;) {
                size_t got = f.read_at(off, window.data(),
                                       static_cast<size_t>(std::min<uint64_t>(window.size(), size - off)));
                if (got == 0) return size;
                if (const void* p = std::memchr(window.data(), '\n', got)) {
                    return off + static_cast<uint64_t>(static_cast<const char*>(p) - window.data()) + 1;
                }
                off += got;
            }
            return size;
        });

        struct Part {
            kernel::ScanResult r;
            bool ok = true;
            std::string error;
        };
        const size_t n = bounds.size() - 1;
        std::vector<Part> parts(n);
        // `buf` is not used past this point -- the calling thread runs
        // chunk tasks too, and they reuse its thread-local buffer.
        pool.parallel_for(n, [&](size_t i) {
            const uint64_t a = bounds[i], b = bounds[i + 1];
            if (b <= a) return; // degenerate empty chunk
            // Own handle per chunk: a synchronous Windows handle serializes
            // all I/O issued through it, which would defeat the point.
            InputFile cf;
            if (!cf.open(os_path) || !scan_byte_range(cf, a, b, thread_read_buffer(), 0, parts[i].r)) {
                parts[i].ok = false;
                parts[i].error = cf.describe_error();
            }
        });
        for (const auto& p : parts) {
            scan.merge(p.r);
            if (!p.ok && ok) { ok = false; error = p.error; }
        }
    }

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
    return result;
}

// ===========================================================================
// Paths and directory listing
// ===========================================================================

fs::path Analyzer::native_long_path(const fs::path& p) {
#ifdef _WIN32
    if (p.native().rfind(L"\\\\?\\", 0) == 0) return p; // already long-path form (directory listings)
    std::error_code ec;
    fs::path abs = fs::absolute(p, ec);
    if (ec) return p;
    // "\\?\" turns off all path normalization, so ".." and "/" must be
    // resolved first.
    std::wstring w = abs.lexically_normal().make_preferred().native();
    if (w.rfind(L"\\\\?\\", 0) == 0) return fs::path(w);
    if (w.rfind(L"\\\\", 0) == 0) return fs::path(L"\\\\?\\UNC\\" + w.substr(2));
    return fs::path(L"\\\\?\\" + w);
#else
    return p;
#endif
}

#ifdef _WIN32
namespace {

// Native enumeration -- much faster than std::filesystem for many files.
// `rel` is the path relative to the scan root, for the display name.
void scan_directory_native(const std::wstring& dir_path, const std::wstring& rel, bool recursive,
                           const std::string& prefix, std::vector<InputEntry>& out) {
    std::wstring base = dir_path;
    if (!base.empty() && base.back() != L'\\') base += L'\\';

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((base + L'*').c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return; // unreadable directory: skip, not fatal

    do {
        if (fd.cFileName[0] == L'.' &&
            (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
            continue;
        }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            // Never follow junctions/symlinks -- they can point back
            // at an ancestor and recurse forever.
            if (recursive && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                scan_directory_native(base + fd.cFileName, rel + fd.cFileName + L'\\', true, prefix, out);
            }
        } else if (looks_like_text_file(fd.cFileName)) {
            uint64_t size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            out.push_back({fs::path(base + fd.cFileName), size, prefix + to_utf8(rel + fd.cFileName)});
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

} // anonymous namespace
#endif

std::vector<InputEntry> Analyzer::list_directory(const fs::path& dirpath, bool recursive,
                                                 const std::string& display_prefix) {
    std::vector<InputEntry> files;
#ifdef _WIN32
    files.reserve(1024);
    scan_directory_native(native_long_path(dirpath).native(), L"", recursive, display_prefix, files);
#else
    // A subdirectory we can't read used to throw out of the iterator and
    // turn the WHOLE scan into "No text files found". Skip permission
    // errors and use error_code overloads so a bad entry only costs itself.
    auto consider = [&](const fs::directory_entry& entry) {
        std::error_code ec;
        if (!entry.is_regular_file(ec) || ec) return;
        if (!looks_like_text_file(entry.path().filename().string())) return;
        uint64_t size = entry.file_size(ec);
        files.push_back({entry.path(), ec ? 0 : size, display_prefix + to_utf8(entry.path().lexically_relative(dirpath))});
    };
    std::error_code ec;
    const auto opts = fs::directory_options::skip_permission_denied;
    if (recursive) {
        fs::recursive_directory_iterator it(dirpath, opts, ec), end;
        for (; !ec && it != end; it.increment(ec)) consider(*it);
    } else {
        fs::directory_iterator it(dirpath, opts, ec), end;
        for (; !ec && it != end; it.increment(ec)) consider(*it);
    }
#endif
    return files;
}

// ===========================================================================
// Many files
// ===========================================================================

std::vector<FileStats> Analyzer::analyze_files(const std::vector<InputEntry>& files, ThreadPool& pool) {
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

    for (size_t idx : large_idx) results[idx] = analyze_file(files[idx].path, pool);
    pool.parallel_for(small_idx.size(), [&](size_t i) {
        size_t idx = small_idx[i];
        results[idx] = analyze_file(files[idx].path, pool);
    });

    for (size_t i = 0; i < files.size(); ++i) results[i].filename = files[i].display;
    return results;
}

std::vector<FileStats> Analyzer::analyze_directory(const fs::path& dirpath, bool recursive, ThreadPool& pool) {
    return analyze_files(list_directory(dirpath, recursive), pool);
}

AggregateStats Analyzer::aggregate(const std::vector<FileStats>& file_stats) noexcept {
    AggregateStats agg;
    for (const auto& fs : file_stats) agg.add(fs);
    return agg;
}

} // namespace fastlog
