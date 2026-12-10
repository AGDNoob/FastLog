#pragma once

#include <cstdint>

namespace fastlog::inspect {

// sorted by severity, level >= Warning means warning or worse
enum class Level : uint8_t { None = 0, Trace, Debug, Info, Warning, Error, Fatal };
constexpr int kLevelCount = 7;

constexpr const char* level_name(Level l) noexcept {
    switch (l) {
        case Level::Trace: return "TRACE";
        case Level::Debug: return "DEBUG";
        case Level::Info: return "INFO";
        case Level::Warning: return "WARN";
        case Level::Error: return "ERROR";
        case Level::Fatal: return "FATAL";
        default: return "-";
    }
}

// whole words, case-insensitive, first kLevelWindow bytes only. whether it's
// really the level field is is_level_token()'s job
struct LevelWord {
    const char* word;
    Level level;
};

constexpr LevelWord kLevelWords[] = {
    {"fatal", Level::Fatal},     {"critical", Level::Fatal}, {"crit", Level::Fatal},
    {"emerg", Level::Fatal},     {"emergency", Level::Fatal}, {"alert", Level::Fatal},
    {"panic", Level::Fatal},     {"severe", Level::Error},   {"error", Level::Error},
    {"warning", Level::Warning}, {"warn", Level::Warning},   {"notice", Level::Info},
    {"info", Level::Info},       {"information", Level::Info}, {"informational", Level::Info},
    {"debug", Level::Debug},     {"trace", Level::Trace},    {"verbose", Level::Trace},
};

constexpr uint32_t kLevelWindow = 512;

// keywords anywhere in the line. give lines without a level field a level.
// "INFO ... retrying" stays INFO but still counts as a keyword
enum class KeywordKind : uint8_t { Error, Warning };

struct Keyword {
    const char* text; // lower case
    KeywordKind kind;
    bool word_start; // "fail" in "failed", not "nofail"
    bool word_end = false; // "invalid", not "invalidSet"
};

constexpr Keyword kKeywords[] = {
    {"error", KeywordKind::Error, false}, // IOError etc
    {"exception", KeywordKind::Error, false},
    {"fail", KeywordKind::Error, true}, // fail/failed/failure/failing
    {"fatal", KeywordKind::Error, true},
    {"panic", KeywordKind::Error, true},
    {"traceback", KeywordKind::Error, true},
    {"segfault", KeywordKind::Error, true},
    {"segmentation fault", KeywordKind::Error, true},
    {"core dumped", KeywordKind::Error, true},
    {"denied", KeywordKind::Error, true},
    {"refused", KeywordKind::Error, true},
    {"abort", KeywordKind::Error, true},
    {"crash", KeywordKind::Error, true},
    {"corrupt", KeywordKind::Error, true},
    {"out of memory", KeywordKind::Error, true},
    {"unreachable", KeywordKind::Error, true},
    {"warn", KeywordKind::Warning, true},
    {"timeout", KeywordKind::Warning, true},
    {"timed out", KeywordKind::Warning, true},
    {"deprecated", KeywordKind::Warning, true},
    {"retry", KeywordKind::Warning, true},
    {"unable to", KeywordKind::Warning, true},
    {"cannot", KeywordKind::Warning, true},
    {"invalid", KeywordKind::Warning, true, true},
};
constexpr int kKeywordCount = static_cast<int>(sizeof(kKeywords) / sizeof(kKeywords[0]));
static_assert(kKeywordCount <= 32, "keyword masks are 32 bits");

} // namespace fastlog::inspect
