#pragma once

#include "levels.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace fastlog::inspect {

// no text stored, LineReader reads it back when needed. keeps millions of matches cheap
struct Match {
    uint64_t line = 0; // 1-based
    uint64_t offset = 0; // offset of the first byte
    int64_t time = INT64_MIN; // ms, if requested and known
    uint32_t length = 0; // without line break. utf-16 files: utf-8 bytes
    Level level = Level::None;
    uint8_t flags = 0;
};
constexpr uint8_t kMatchHasKeyword = 1;
constexpr uint8_t kMatchHasSearchHit = 2;
constexpr uint8_t kMatchContinuation = 4; // stack trace line

struct TimeCount {
    int64_t t = 0; // bucket start, ms
    uint32_t errors = 0, warnings = 0;
};

// same line apart from numbers -> one group ("serving blk_# to /#.#.#.#:")
struct Group {
    std::string pattern; // numbers -> '#'
    uint64_t count = 0;
    uint64_t first_line = 0;
    uint64_t first_offset = 0;
    Level level = Level::None;
};

// the entry (head line + continuation lines) the next line might belong to
struct EntryState {
    bool open = false;
    bool has_time = false;
    Level level = Level::None;
    int64_t time = INT64_MIN;
    int64_t last_time = INT64_MIN;
    bool gap = false; // blank line above, could still continue (go panic)
    bool go = false;
};

constexpr int kHistogramBuckets = 120;
// power-of-two byte buckets so parts of a file (and grown files) add up exactly
constexpr int kPositionBuckets = 480;

uint64_t position_unit(uint64_t file_size) noexcept;

struct Result {
    bool enabled = false; // false = measured only
    uint64_t lines = 0;
    // entries per effective level (level field, or keywords if there's none).
    // continuation lines are counted separately
    std::array<uint64_t, kLevelCount> level_lines{};
    uint64_t continuation_lines = 0;
    uint64_t lines_with_level_field = 0;
    int64_t time_first = INT64_MIN, time_last = INT64_MIN;
    int64_t time_unit = 60000;
    std::vector<TimeCount> time_counts;
    std::array<uint64_t, kKeywordCount> keyword_lines{};
    uint64_t selected = 0; // all of them, even past max_stored
    std::vector<Match> matches;
    std::vector<Group> groups; // most frequent first
    uint64_t grouped_lines = 0;
    uint64_t pos_unit = 1;
    std::array<uint32_t, kPositionBuckets> pos_errors{};
    std::array<uint32_t, kPositionBuckets> pos_warnings{};
    // still-open entry at the end + whether the last line had no newline (live mode)
    EntryState end_entry;
    bool open_last_line = false;

    uint64_t errors() const noexcept {
        return level_lines[static_cast<int>(Level::Error)] + level_lines[static_cast<int>(Level::Fatal)];
    }
    uint64_t warnings() const noexcept { return level_lines[static_cast<int>(Level::Warning)]; }
};

// a stored bucket spanning two columns gets split by overlap
struct PositionHistogram {
    std::array<uint32_t, kHistogramBuckets> errors{}, warnings{};
};
PositionHistogram position_histogram(const Result& r, uint64_t file_size);

// cli prints them while the rest of the file is still being analyzed
class MatchSink {
public:
    virtual ~MatchSink() = default;
    // for .gz the offsets refer to the unpacked copy. utf16: 0 no, 1 LE, 2 BE
    virtual void begin(const std::string& path_utf8, uint64_t data_start, int utf16) {
        (void)path_utf8;
        (void)data_start;
        (void)utf16;
    }
    virtual void match(const Match& m) = 0;
};

} // namespace fastlog::inspect
