#pragma once

#include "stats.hpp"
#include <filesystem>
#include <string>
#include <vector>

namespace fastlog {

// Forward-declared rather than #include "pool.hpp": callers only ever
// need a reference to an existing pool here.
class ThreadPool;
namespace inspect {
class Query;
class MatchSink;
struct EntryState;
} // namespace inspect

// What analyze_file does beyond the defaults.
struct AnalyzeOptions {
    // Inspect lines (levels, keywords, search; see inspect/inspector.hpp).
    const inspect::Query* query = nullptr;
    // Encoding, line length and delimiter statistics. Off: only lines are
    // inspected (what a plain search needs, faster).
    bool byte_stats = true;
    // Selected lines go to the sink, in file order, while the file is
    // analyzed, instead of into insights.matches.
    inspect::MatchSink* sink = nullptr;
    // Stop after the last line break: the line after it may still be
    // being written (live mode).
    bool complete_lines = false;
    // Continue the analysis of a grown file at `from` (an analyzed_end of
    // an earlier result), with `entry` as the entry open there. Line
    // numbers in the result then count from `from`.
    uint64_t from = 0;
    const inspect::EntryState* entry = nullptr;
    // Error/warning groups kept (the most frequent).
    size_t keep_groups = 500;
};

// Hash of the first bytes of a file (FileStats::head_hash).
uint64_t head_hash(const char* p, size_t n) noexcept;

// One file to analyze: where it is, its size at discovery time (used only
// for scheduling), and the name to report it under (UTF-8).
struct InputEntry {
    std::filesystem::path path;
    uint64_t size = 0;
    std::string display;
};

class Analyzer {
public:
    // Analyzes one file. Large files are split into newline-snapped chunks
    // that run on `pool`; result.filename is the file's own name.
    // With a `query`, lines are also inspected (levels, keywords, search;
    // see inspect/inspector.hpp) in the same pass; results in .insights.
    // Without `byte_stats` only lines are inspected (no encoding, line
    // length, delimiter statistics): what a plain search needs, faster.
    // gzip files are decompressed into the temp directory first.
    static FileStats analyze_file(const std::filesystem::path& filepath, ThreadPool& pool,
                                  const inspect::Query* query = nullptr, bool byte_stats = true);
    static FileStats analyze_file(const std::filesystem::path& filepath, ThreadPool& pool, const AnalyzeOptions& opt);

    // Lists the text files under `dirpath` (see looks_like_text_file in
    // analyzer.cpp). Each entry's display name is its path relative to
    // `dirpath`, prefixed with `display_prefix` -- so files with the same
    // name in different subdirectories are distinguishable in the output.
    // Unreadable subdirectories are skipped, not fatal.
    static std::vector<InputEntry> list_directory(const std::filesystem::path& dirpath, bool recursive,
                                                  const std::string& display_prefix = "");

    // Analyzes many files on one shared pool without ever nesting the
    // two kinds of parallelism (see analyzer.cpp). Results are in the
    // same order as `files`, with filename set to each entry's display.
    static std::vector<FileStats> analyze_files(const std::vector<InputEntry>& files, ThreadPool& pool,
                                                const inspect::Query* query = nullptr, bool byte_stats = true);
    // The same with options (`sink`, `from` and `entry` must not be set).
    static std::vector<FileStats> analyze_files(const std::vector<InputEntry>& files, ThreadPool& pool,
                                                const AnalyzeOptions& opt);

    // list_directory + analyze_files.
    static std::vector<FileStats> analyze_directory(const std::filesystem::path& dirpath, bool recursive,
                                                    ThreadPool& pool, const inspect::Query* query = nullptr);

    // Text encoding from the first bytes: BOM, or UTF-16 recognized by its
    // NUL-byte pattern. utf16: 0 = 8-bit/UTF-8, 1 = UTF-16 LE, 2 = UTF-16 BE.
    struct TextEncoding {
        int utf16 = 0;
        size_t bom_len = 0;
    };
    static TextEncoding detect_encoding(const unsigned char* p, size_t n) noexcept;

    static AggregateStats aggregate(const std::vector<FileStats>& file_stats) noexcept;
};

} // namespace fastlog
