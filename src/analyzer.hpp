#pragma once

#include "stats.hpp"
#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

namespace fastlog {

// fwd decl, pool.hpp drags in way too much
class ThreadPool;
namespace inspect {
class Query;
class MatchSink;
struct EntryState;
} // namespace inspect

struct AnalyzeOptions {
    const inspect::Query* query = nullptr;
    // off = only look at lines. plain search doesn't need the rest
    bool byte_stats = true;
    // if set, matched lines get streamed here instead of collected
    inspect::MatchSink* sink = nullptr;
    // live mode: the last line might still be half written
    bool complete_lines = false;
    // resume a file that grew, at `from` (analyzed_end of the last run)
    uint64_t from = 0;
    const inspect::EntryState* entry = nullptr;
    size_t keep_groups = 500;
    // set from another thread to bail out
    const std::atomic<bool>* cancel = nullptr;
    std::atomic<uint64_t>* progress = nullptr;
};

uint64_t head_hash(const char* p, size_t n) noexcept;

struct InputEntry {
    std::filesystem::path path;
    uint64_t size = 0;
    std::string display;
};

class Analyzer {
public:
    // big files get chunked and run on the pool. .gz gets unpacked to temp first
    static FileStats analyze_file(const std::filesystem::path& filepath, ThreadPool& pool,
                                  const inspect::Query* query = nullptr, bool byte_stats = true);
    static FileStats analyze_file(const std::filesystem::path& filepath, ThreadPool& pool, const AnalyzeOptions& opt);

    // names are relative to dirpath. unreadable subdirs are skipped
    static std::vector<InputEntry> list_directory(const std::filesystem::path& dirpath, bool recursive,
                                                  const std::string& display_prefix = "");

    // doesn't nest the two kinds of parallelism, see analyzer.cpp
    static std::vector<FileStats> analyze_files(const std::vector<InputEntry>& files, ThreadPool& pool,
                                                const inspect::Query* query = nullptr, bool byte_stats = true);
    // sink/from/entry must stay unset here
    static std::vector<FileStats> analyze_files(const std::vector<InputEntry>& files, ThreadPool& pool,
                                                const AnalyzeOptions& opt);

    static std::vector<FileStats> analyze_directory(const std::filesystem::path& dirpath, bool recursive,
                                                    ThreadPool& pool, const inspect::Query* query = nullptr);

    // utf16: 0 = 8-bit/utf-8, 1 = LE, 2 = BE
    struct TextEncoding {
        int utf16 = 0;
        size_t bom_len = 0;
    };
    static TextEncoding detect_encoding(const unsigned char* p, size_t n) noexcept;

    static AggregateStats aggregate(const std::vector<FileStats>& file_stats) noexcept;
};

} // namespace fastlog
