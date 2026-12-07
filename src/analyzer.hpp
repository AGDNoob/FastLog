#pragma once

#include "stats.hpp"
#include <filesystem>
#include <string>
#include <vector>

namespace fastlog {

// Forward-declared rather than #include "pool.hpp": callers only ever
// need a reference to an existing pool here.
class ThreadPool;
namespace inspect { class Query; }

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
    static FileStats analyze_file(const std::filesystem::path& filepath, ThreadPool& pool,
                                  const inspect::Query* query = nullptr);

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
                                                const inspect::Query* query = nullptr);

    // list_directory + analyze_files.
    static std::vector<FileStats> analyze_directory(const std::filesystem::path& dirpath, bool recursive,
                                                    ThreadPool& pool, const inspect::Query* query = nullptr);

    static AggregateStats aggregate(const std::vector<FileStats>& file_stats) noexcept;
};

} // namespace fastlog
