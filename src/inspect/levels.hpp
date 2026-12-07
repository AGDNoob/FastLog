#pragma once

// Log levels and issue keywords: the vocabulary the inspector looks for.

#include <cstdint>

namespace fastlog::inspect {

// Ordered by severity, so "level >= Level::Warning" means "warning or worse".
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

// Words that name a log level, matched case-insensitively as whole words in
// the first kLevelWindow bytes of a line. Whether a match really is the
// line's level field (and not just a word in the message) is decided by
// is_level_token() in inspector.cpp: upper case ("ERROR"), or set apart
// like a field ("[error]", "level=error", "\"level\":\"error\"", " error: ",
// a column followed by several spaces).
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

// A level field further into the line than this is not taken as the level.
constexpr uint32_t kLevelWindow = 512;

// Keywords that point at a problem, wherever they are in the line. They are
// counted per line for the summary, and they give a line without a level
// field a level: an error keyword makes it an error, a warning keyword a
// warning. Lines WITH a level field keep that level -- "INFO ... retrying"
// stays INFO -- but still count towards the keyword statistics.
enum class KeywordKind : uint8_t { Error, Warning };

struct Keyword {
    const char* text;    // lower case; matched ASCII-case-insensitively
    KeywordKind kind;
    bool word_start;     // must start a word ("fail" in "failed", not in "nofail")
    bool word_end = false; // must also end one ("invalid", not "invalidSet")
};

constexpr Keyword kKeywords[] = {
    {"error", KeywordKind::Error, false}, // also IOError, OSError
    {"exception", KeywordKind::Error, false}, // also NullPointerException
    {"fail", KeywordKind::Error, true},   // fail, failed, failure, failing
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
    {"retry", KeywordKind::Warning, true}, // retry, retrying
    {"unable to", KeywordKind::Warning, true},
    {"cannot", KeywordKind::Warning, true},
    {"invalid", KeywordKind::Warning, true, true},
};
constexpr int kKeywordCount = static_cast<int>(sizeof(kKeywords) / sizeof(kKeywords[0]));
static_assert(kKeywordCount <= 32, "keyword masks are 32 bits");

} // namespace fastlog::inspect
