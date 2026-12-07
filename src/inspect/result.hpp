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
    uint32_t length = 0; // bytes up to (not including) the line break; for UTF-16 files: UTF-8 bytes
    Level level = Level::None;
    uint8_t flags = 0;   // kMatchHasKeyword | kMatchHasSearchHit
};
constexpr uint8_t kMatchHasKeyword = 1;
constexpr uint8_t kMatchHasSearchHit = 2;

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

constexpr int kHistogramBuckets = 120;

struct Result {
    bool enabled = false;      // false: the file was only measured, not inspected
    uint64_t lines = 0;
    // Lines per effective level: the line's level field, or -- for lines
    // without one -- the level implied by error/warning keywords.
    std::array<uint64_t, kLevelCount> level_lines{};
    // Lines that had an explicit level field (the rest were inferred or none).
    uint64_t lines_with_level_field = 0;
    std::array<uint64_t, kKeywordCount> keyword_lines{};
    uint64_t selected = 0;     // lines matching the query (all of them, even past max_stored)
    std::vector<Match> matches; // the first max_stored selected lines, in file order
    std::vector<Group> groups;  // most frequent first
    uint64_t grouped_lines = 0; // error/warning lines covered by `groups`
    // Where errors/warnings are: counts per 1/kHistogramBuckets of the file.
    std::array<uint32_t, kHistogramBuckets> hist_errors{};
    std::array<uint32_t, kHistogramBuckets> hist_warnings{};

    uint64_t errors() const noexcept {
        return level_lines[static_cast<int>(Level::Error)] + level_lines[static_cast<int>(Level::Fatal)];
    }
    uint64_t warnings() const noexcept { return level_lines[static_cast<int>(Level::Warning)]; }
};

} // namespace fastlog::inspect
