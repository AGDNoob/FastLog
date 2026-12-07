#pragma once

// Line-level analysis: log levels, error/warning keywords, entries that span
// several lines (stack traces), timestamps, search (text, regex, fields) and
// grouping of similar error lines. Runs in the same pass as the byte
// statistics, on the same blocks (see analyzer.cpp): every chunk of a file
// gets its own ChunkInspector, and the chunk results are merged in order.

#include "fields.hpp"
#include "levels.hpp"
#include "matcher.hpp"
#include "regex.hpp"
#include "result.hpp"
#include "timestamp.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fastlog::inspect {

enum class CaseMode : uint8_t {
    Smart,       // case-insensitive, unless the search text contains capitals
    Insensitive,
    Sensitive,
};

struct Options {
    // Which lines are selected. A line is selected if it passes every
    // criterion that is set:
    std::vector<std::string> search;  // contains any of these, or ...
    std::vector<std::string> regex;   // ... matches any of these
    std::vector<std::string> all_of;  // contains every one of these
    std::vector<FieldCond> where;     // fields match all of these
    std::vector<std::string> exclude; // contains none of these
    CaseMode case_mode = CaseMode::Smart;
    bool whole_word = false;          // search/all_of/exclude texts must be whole words
    Level min_level = Level::None;    // at this level or worse
    int64_t since = kNoTime;          // time range (the line's own timestamp,
    int64_t until = kNoTime;          // or that of the entry it belongs to)
    bool all_lines = false;           // select every line (the rest still applies)

    // What is collected.
    uint64_t max_stored = UINT64_MAX; // keep at most this many matches per file
    bool groups = true;               // group similar error/warning lines
    bool line_stats = true;           // levels and keywords of every line (false:
                                      // only selected lines are looked at -- faster)
    bool multiline = true;            // continuation lines join the entry above
    bool timeline = false;            // errors/warnings over time, first/last time
    bool match_times = false;         // timestamp of every stored match
    int default_year = 0;             // for timestamps without a year; 0 = this year
};

// Compiled, immutable form of Options, shared by all threads.
class Query {
public:
    explicit Query(Options o);

    // A regex that didn't compile, or "" if all is well.
    const std::string& error() const noexcept { return error_; }

    const Options& options() const noexcept { return opt_; }
    // Literals of the dense pass (levels, keywords, search) and of the
    // sparse pass (only what selected lines must contain).
    const MultiMatcher& matcher() const noexcept { return matcher_; }
    const MultiMatcher& sparse_matcher() const noexcept { return sparse_matcher_; }
    const MultiMatcher& level_matcher() const noexcept { return level_matcher_; }
    const std::vector<Regex>& regexes() const noexcept { return regexes_; }

    // True if lines are selected at all.
    bool selects() const noexcept { return selects_; }
    // True if only lines containing one of the sparse literals can be
    // selected and nothing else is needed: then lines without such a
    // literal are skipped without looking at them (much faster).
    bool sparse() const noexcept { return sparse_; }
    bool has_text_criteria() const noexcept { return text_criteria_; }
    bool needs_times() const noexcept { return needs_times_; }

    // Literal tags: kind in the top byte, index below.
    enum Kind : uint32_t { kLevelWord = 0, kKeyword = 1, kSearch = 2, kExclude = 3, kRegexReq = 4, kAllOf = 5, kFieldKey = 6 };
    static Kind kind_of(uint32_t tag) noexcept { return static_cast<Kind>(tag >> 24); }
    static uint32_t index_of(uint32_t tag) noexcept { return tag & 0xFFFFFF; }

private:
    Options opt_;
    std::string error_;
    MultiMatcher matcher_, sparse_matcher_, level_matcher_;
    std::vector<Regex> regexes_;
    std::vector<bool> regex_has_req_;
    std::vector<bool> regex_prefix_; // matched only where its prefix() occurs
    bool selects_ = false, sparse_ = false, text_criteria_ = false, needs_times_ = false;
    friend class ChunkInspector;
};

// Where the search criteria hit in a line, for highlighting and -o.
// One per thread (regexes keep a cache).
class Highlighter {
public:
    explicit Highlighter(const Query& q);
    // Sorted, non-overlapping [begin, end) byte ranges.
    std::vector<std::pair<size_t, size_t>> spans(const char* p, size_t n);

private:
    const Query& q_;
    std::vector<std::unique_ptr<RegexSearcher>> res_;
    std::vector<Hit> hits_;
};

// State carried from one line to the next: the entry (head line plus its
// continuation lines) the current line may belong to.
struct EntryState {
    bool open = false;
    bool has_time = false; // the head line starts with a timestamp
    Level level = Level::None;
    int64_t time = kNoTime;     // the head line's time (if computed)
    int64_t last_time = kNoTime; // last timestamp seen in any line
};

// Inspects one contiguous range of a file. Feed it the range's bytes in
// order (any block sizes); line numbers it records are relative to the
// range until merge() rebases them.
class ChunkInspector {
public:
    ChunkInspector(const Query& q, uint64_t file_size);
    ~ChunkInspector();

    // 8-bit / UTF-8 text: `p` holds file bytes [file_off, file_off + n).
    void feed(const char* p, size_t n, uint64_t file_off);
    // UTF-16 text (converted to UTF-8 line by line). Blocks must start at an
    // even distance from the range start.
    void feed_utf16(const unsigned char* p, size_t n, bool big_endian, uint64_t file_off);
    // End of the range: handles a last line without a line break.
    void finish();

    // Lines just before this range (the first one is skipped unless
    // starts_at_line: it is usually partial): sets up the entry and last
    // timestamp they leave open, so a range starting inside a stack trace
    // continues it.
    void seed(const char* p, size_t n, bool starts_at_line);
    const EntryState& entry_state() const noexcept { return entry_; }
    void set_entry_state(const EntryState& e) noexcept { entry_ = e; }

    Result& result() noexcept { return r_; }
    uint64_t lines() const noexcept { return r_.lines; }

    // Combines the results of consecutive ranges of one file (in file
    // order): rebases line numbers, keeps the first `max_stored` matches,
    // merges groups and keeps the `keep_groups` largest.
    static Result merge(std::vector<Result>&& chunks, uint64_t max_stored, size_t keep_groups);

private:
    void process_region(const char* p, size_t n, uint64_t file_off);
    void process_sparse(const char* p, size_t n, uint64_t file_off);
    void process_line(const char* p, size_t len, uint64_t file_off, uint64_t full_len, const Hit* hits, size_t nhits,
                      uint32_t hit_base);
    void sparse_line(const char* p, size_t len, uint64_t file_off, uint64_t full_len, uint64_t line_no,
                     const Hit* hits, size_t nhits, uint32_t hit_base);
    void standalone_line(const char* p, size_t len, uint64_t file_off, uint64_t full_len);
    bool text_selected(const char* p, size_t len, const Hit* hits, size_t nhits, uint32_t hit_base, bool* excluded);
    void store(uint64_t line, uint64_t file_off, uint64_t full_len, Level level, uint8_t flags, int64_t time);
    void add_group(const char* p, size_t len, size_t from, Level level, uint64_t file_off);
    void count_time(int64_t t, Level level);
    void note_time(int64_t t) noexcept;
    RegexSearcher& searcher(size_t i);

    const Query& q_;
    uint64_t file_size_;
    int year_;
    Result r_;
    std::vector<Hit> hits_, line_hits_;
    std::vector<std::unique_ptr<RegexSearcher>> res_;
    EntryState entry_;

    // A line that continues past the end of the last block.
    std::string carry_;
    bool carry_active_ = false;
    uint64_t carry_off_ = 0;
    uint64_t carry_len_ = 0; // full length, even if more than carry_ holds

    // UTF-16 decoding state
    uint32_t pending_high_ = 0;
    bool utf16_line_open_ = false;

    std::unordered_map<uint64_t, uint32_t> group_index_;
    std::unordered_map<int64_t, uint32_t> time_index_; // time bucket -> index into r_.time_counts
};

} // namespace fastlog::inspect
