#pragma once

// What the inspector reports for one file (see inspector.hpp).

#include "levels.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace fastlog::inspect {

// One selected line. The text itself is not stored -- it is read back from
// the file when needed (LineReader), so millions of matches stay cheap.
struct Match {
    uint64_t line = 0;   // 1-based line number
    uint64_t offset = 0; // file offset of the line's first byte
    int64_t time = INT64_MIN; // timestamp (ms, see timestamp.hpp) if requested and known
    uint32_t length = 0; // bytes up to (not including) the line break; for UTF-16 files: UTF-8 bytes
    Level level = Level::None;
    uint8_t flags = 0;   // kMatchHasKeyword | kMatchHasSearchHit | kMatchContinuation
};
constexpr uint8_t kMatchHasKeyword = 1;
constexpr uint8_t kMatchHasSearchHit = 2;
constexpr uint8_t kMatchContinuation = 4; // belongs to the entry above (stack trace line)

// Errors and warnings per time bucket (see Result::time_counts).
struct TimeCount {
    int64_t t = 0; // bucket start, ms
    uint32_t errors = 0, warnings = 0;
};

// Error/warning lines that are the same apart from numbers (ids, times,
// addresses, sizes) form one group: "Got exception while serving blk_# to
// /#.#.#.#:" instead of ten thousand slightly different lines.
struct Group {
    std::string pattern;      // normalized text, numbers replaced by '#'
    uint64_t count = 0;
    uint64_t first_line = 0;  // 1-based
    uint64_t first_offset = 0;
    Level level = Level::None;
};

// State carried from one line to the next: the entry (head line plus its
// continuation lines) the current line may belong to.
struct EntryState {
    bool open = false;
    bool has_time = false; // the head line starts with a timestamp
    Level level = Level::None;
    int64_t time = INT64_MIN;      // the head line's time (if computed)
    int64_t last_time = INT64_MIN; // last timestamp seen in any line
    bool gap = false; // the line above was blank, the entry may go on (Go panic)
    bool go = false;  // the entry is a Go panic with its goroutines
};

// Columns of the "where in the file" histogram that is shown and printed.
constexpr int kHistogramBuckets = 120;
// Buckets it is stored in: pos_unit bytes each, pos_unit a power of two.
// Because a bucket covers a fixed byte range, results of consecutive
// parts of a file, and a file that has grown, can be added up exactly.
constexpr int kPositionBuckets = 480;

// Smallest power of two that covers `file_size` in kPositionBuckets buckets.
uint64_t position_unit(uint64_t file_size) noexcept;

struct Result {
    bool enabled = false;      // false: the file was only measured, not inspected
    uint64_t lines = 0;
    // Entries per effective level: the line's level field, or -- for lines
    // without one -- the level implied by error/warning keywords. An entry
    // is a line plus the continuation lines below it (stack traces etc.);
    // those are counted in continuation_lines, not here. Without
    // multiline handling every line is an entry.
    std::array<uint64_t, kLevelCount> level_lines{};
    uint64_t continuation_lines = 0;
    // Lines that had an explicit level field (the rest were inferred or none).
    uint64_t lines_with_level_field = 0;
    // Timestamps: earliest and latest seen (if Options::timeline), and
    // errors/warnings per time_unit, sorted by time.
    int64_t time_first = INT64_MIN, time_last = INT64_MIN;
    int64_t time_unit = 60000;
    std::vector<TimeCount> time_counts;
    std::array<uint64_t, kKeywordCount> keyword_lines{};
    uint64_t selected = 0;     // lines matching the query (all of them, even past max_stored)
    std::vector<Match> matches; // the first max_stored selected lines, in file order
    std::vector<Group> groups;  // most frequent first
    uint64_t grouped_lines = 0; // error/warning lines covered by `groups`
    // Where errors/warnings are: counts per pos_unit bytes of the file
    // (see position_histogram()).
    uint64_t pos_unit = 1;
    std::array<uint32_t, kPositionBuckets> pos_errors{};
    std::array<uint32_t, kPositionBuckets> pos_warnings{};
    // After the last line: the entry still open (to continue the analysis
    // of a growing file), and whether that line had no line break.
    EntryState end_entry;
    bool open_last_line = false;

    uint64_t errors() const noexcept {
        return level_lines[static_cast<int>(Level::Error)] + level_lines[static_cast<int>(Level::Fatal)];
    }
    uint64_t warnings() const noexcept { return level_lines[static_cast<int>(Level::Warning)]; }
};

// Errors and warnings per 1/kHistogramBuckets of a file of `file_size`
// bytes. A stored bucket that spans two columns is split by overlap.
struct PositionHistogram {
    std::array<uint32_t, kHistogramBuckets> errors{}, warnings{};
};
PositionHistogram position_histogram(const Result& r, uint64_t file_size);

// Receives selected lines in file order instead of storing them (the
// command line prints them while the rest of the file is analyzed).
class MatchSink {
public:
    virtual ~MatchSink() = default;
    // Before the first match: the file the offsets refer to (for a .gz
    // file, its decompressed copy), where its text starts, and whether it
    // is UTF-16 (0 = no, 1 = LE, 2 = BE).
    virtual void begin(const std::string& path_utf8, uint64_t data_start, int utf16) {
        (void)path_utf8;
        (void)data_start;
        (void)utf16;
    }
    virtual void match(const Match& m) = 0;
};

} // namespace fastlog::inspect
