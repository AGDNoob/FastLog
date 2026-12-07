#pragma once

// Line-level analysis: log levels, error/warning keywords, keyword search,
// and grouping of similar error lines. Runs in the same pass as the byte
// statistics, on the same blocks (see analyzer.cpp): every chunk of a file
// gets its own ChunkInspector, and the chunk results are merged in order.

#include "levels.hpp"
#include "matcher.hpp"
#include "result.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace fastlog::inspect {

enum class CaseMode : uint8_t {
    Smart,       // case-insensitive, unless the search text contains capitals
    Insensitive,
    Sensitive,
};

struct Options {
    std::vector<std::string> search;  // select lines containing any of these
    std::vector<std::string> exclude; // ... but not any of these
    CaseMode case_mode = CaseMode::Smart;
    bool whole_word = false;          // search/exclude texts must be whole words
    Level min_level = Level::None;    // select lines at this level or worse
    bool all_lines = false;           // select every line (exclude still applies)
    uint64_t max_stored = UINT64_MAX; // keep at most this many matches per file
    bool groups = true;               // group similar error/warning lines
};

// Compiled, immutable form of Options, shared by all threads.
class Query {
public:
    explicit Query(Options o);

    const Options& options() const noexcept { return opt_; }
    const MultiMatcher& matcher() const noexcept { return matcher_; }
    // True if lines are selected at all (search, level filter or all_lines).
    bool selects() const noexcept { return selects_; }

    // Literal tags: kind in the top byte, index below.
    enum Kind : uint32_t { kLevelWord = 0, kKeyword = 1, kSearch = 2, kExclude = 3 };
    static Kind kind_of(uint32_t tag) noexcept { return static_cast<Kind>(tag >> 24); }
    static uint32_t index_of(uint32_t tag) noexcept { return tag & 0xFFFFFF; }

private:
    Options opt_;
    MultiMatcher matcher_;
    bool selects_ = false;
};

// Inspects one contiguous range of a file. Feed it the range's bytes in
// order (any block sizes); line numbers it records are relative to the
// range until merge_chunk() rebases them.
class ChunkInspector {
public:
    ChunkInspector(const Query& q, uint64_t file_size);

    // 8-bit / UTF-8 text: `p` holds file bytes [file_off, file_off + n).
    void feed(const char* p, size_t n, uint64_t file_off);
    // UTF-16 text (converted to UTF-8 line by line). Blocks must start at an
    // even distance from the range start.
    void feed_utf16(const unsigned char* p, size_t n, bool big_endian, uint64_t file_off);
    // End of the range: handles a last line without a line break.
    void finish();

    Result& result() noexcept { return r_; }
    uint64_t lines() const noexcept { return r_.lines; }

    // Combines the results of consecutive ranges of one file (in file
    // order): rebases line numbers, keeps the first `max_stored` matches,
    // merges groups and keeps the `keep_groups` largest.
    static Result merge(std::vector<Result>&& chunks, uint64_t max_stored, size_t keep_groups);

private:
    void process_region(const char* p, size_t n, uint64_t file_off);
    void process_line(const char* p, size_t len, uint64_t file_off, uint64_t full_len, const Hit* hits, size_t nhits,
                      uint32_t hit_base);
    void standalone_line(const char* p, size_t len, uint64_t file_off, uint64_t full_len);
    void add_group(const char* p, size_t len, size_t from, Level level, uint64_t file_off);

    const Query& q_;
    uint64_t file_size_;
    Result r_;
    std::vector<Hit> hits_;

    // A line that continues past the end of the last block.
    std::string carry_;
    bool carry_active_ = false;
    uint64_t carry_off_ = 0;
    uint64_t carry_len_ = 0; // full length, even if more than carry_ holds

    // UTF-16 decoding state
    uint32_t pending_high_ = 0;
    bool utf16_line_open_ = false;

    std::unordered_map<uint64_t, uint32_t> group_index_;
};

} // namespace fastlog::inspect
