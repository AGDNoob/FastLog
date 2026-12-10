#pragma once

// levels, keywords, stack traces, timestamps, search, grouping. runs in the
// same pass as the byte stats; one ChunkInspector per chunk, merged in order

#include "fields.hpp"
#include "levels.hpp"
#include "matcher.hpp"
#include "regex.hpp"
#include "result.hpp"
#include "timestamp.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fastlog::inspect {

enum class CaseMode : uint8_t {
    Smart, // case-insensitive unless there's a capital in it
    Insensitive,
    Sensitive,
};

struct Options {
    // a line is selected if it passes everything that's set
    std::vector<std::string> search; // any of these, or...
    std::vector<std::string> regex; // ...any of these
    std::vector<std::string> all_of;
    std::vector<FieldCond> where;
    std::vector<std::string> exclude;
    CaseMode case_mode = CaseMode::Smart;
    bool whole_word = false;
    Level min_level = Level::None; // this level or worse
    int64_t since = kNoTime; // line's own time, or its entry's
    int64_t until = kNoTime;
    bool all_lines = false;

    uint64_t max_stored = UINT64_MAX; // per file
    bool groups = true;               // group similar error/warning lines
    bool line_stats = true; // false = only look at selected lines (faster)
    bool multiline = true; // continuation lines join the entry above
    bool timeline = false;
    bool match_times = false;
    int default_year = 0; // 0 = this year
};

class Query {
public:
    explicit Query(Options o);

    const std::string& error() const noexcept { return error_; }

    const Options& options() const noexcept { return opt_; }
    const MultiMatcher& matcher() const noexcept { return matcher_; }
    const MultiMatcher& sparse_matcher() const noexcept { return sparse_matcher_; }
    const MultiMatcher& level_matcher() const noexcept { return level_matcher_; }
    const std::vector<Regex>& regexes() const noexcept { return regexes_; }

    bool selects() const noexcept { return selects_; }
    // lines without one of the sparse literals can be skipped unseen
    bool sparse() const noexcept { return sparse_; }
    bool has_text_criteria() const noexcept { return text_criteria_; }
    bool needs_times() const noexcept { return needs_times_; }

    // kind in the top byte, index below
    enum Kind : uint32_t {
        kLevelWord = 0, kKeyword = 1, kSearch = 2, kExclude = 3, kRegexReq = 4, kAllOf = 5, kFieldKey = 6,
        kShape = 7 // see kShapeLiterals
    };
    static Kind kind_of(uint32_t tag) noexcept { return static_cast<Kind>(tag >> 24); }
    static uint32_t index_of(uint32_t tag) noexcept { return tag & 0xFFFFFF; }

private:
    Options opt_;
    std::string error_;
    MultiMatcher matcher_, sparse_matcher_, level_matcher_;
    std::vector<Regex> regexes_;
    std::vector<bool> regex_has_req_;
    std::vector<bool> regex_prefix_; // only tried where prefix() occurs
    bool selects_ = false, sparse_ = false, text_criteria_ = false, needs_times_ = false;
    friend class ChunkInspector;
};

// for highlighting and -o. one per thread (regex cache)
class Highlighter {
public:
    explicit Highlighter(const Query& q);
    // sorted, non-overlapping
    std::vector<std::pair<size_t, size_t>> spans(const char* p, size_t n);

private:
    const Query& q_;
    std::vector<std::unique_ptr<RegexSearcher>> res_;
    std::vector<Hit> hits_;
};

// feed it the bytes in order, any block size. line numbers are relative until merge()
class ChunkInspector {
public:
    ChunkInspector(const Query& q, uint64_t file_size);
    ~ChunkInspector();

    void feed(const char* p, size_t n, uint64_t file_off);
    // blocks must start at an even offset from the range start
    void feed_utf16(const unsigned char* p, size_t n, bool big_endian, uint64_t file_off);
    void finish();

    // lines right before the range, so a chunk that starts inside a stack trace
    // continues it (first one skipped unless starts_at_line, it's usually partial)
    void seed(const char* p, size_t n, bool starts_at_line);
    const EntryState& entry_state() const noexcept { return entry_; }
    void set_entry_state(const EntryState& e) noexcept { entry_ = e; }

    Result& result() noexcept { return r_; }
    uint64_t lines() const noexcept { return r_.lines; }

    // matches go to the sink instead of result().matches
    void set_sink(MatchSink* sink) noexcept { sink_ = sink; }
    // once *stop is set nothing more is stored. still counts though
    void set_stop(const std::atomic<bool>* stop) noexcept { stop_ = stop; }

    // rebases line numbers, keeps first max_stored matches and the keep_groups largest groups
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
    bool wants_store() const noexcept;
    void store(uint64_t line, uint64_t file_off, uint64_t full_len, Level level, uint8_t flags, int64_t time);
    void add_group(const char* p, size_t len, size_t from, Level level, uint64_t file_off);
    void count_time(int64_t t, Level level);
    void note_time(int64_t t) noexcept;
    RegexSearcher& searcher(size_t i);

    const Query& q_;
    uint64_t file_size_;
    int year_;
    Result r_;
    MatchSink* sink_ = nullptr;
    const std::atomic<bool>* stop_ = nullptr;
    uint64_t sunk_ = 0;
    std::vector<Hit> hits_, line_hits_;
    std::vector<std::unique_ptr<RegexSearcher>> res_;
    EntryState entry_;

    std::string carry_;
    bool carry_active_ = false;
    uint64_t carry_off_ = 0;
    uint64_t carry_len_ = 0; // full length even if carry_ holds less

    uint32_t pending_high_ = 0;
    bool utf16_line_open_ = false;

    std::unordered_map<uint64_t, uint32_t> group_index_;
    std::unordered_map<int64_t, uint32_t> time_index_; // bucket -> index into r_.time_counts
};

// one chunk at a time as they finish, so they don't pile up in RAM.
// also continues a finished result in live mode
class ResultMerger {
public:
    explicit ResultMerger(uint64_t max_stored, MatchSink* sink = nullptr);

    void start_from(Result&& base);
    void add(Result&& part);
    // later ranges don't need any once this is true
    bool storage_full() const noexcept { return (sink_ ? sunk_ : acc_.matches.size()) >= max_stored_; }
    uint64_t lines() const noexcept { return acc_.lines; }
    Result finish(size_t keep_groups);

private:
    void set_time_unit(int64_t unit);
    void add_time(const TimeCount& x);

    Result acc_;
    uint64_t max_stored_;
    MatchSink* sink_;
    uint64_t sunk_ = 0;
    bool any_ = false;
    std::unordered_map<std::string, size_t> group_at_;
    std::unordered_map<int64_t, size_t> time_at_;
};

} // namespace fastlog::inspect
