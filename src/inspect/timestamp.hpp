#pragma once

// Timestamps at the start of log lines. Recognized (anywhere in the first
// 64 bytes, so "[...]", "<13>", an IP or a JSON key in front are fine):
//
//   2026-12-07T10:15:30.123Z   2026-12-07 10:15:30,123 +0100   2026/12/07 10:15:30
//   07/Dec/2026:10:15:30 +0100 (Apache/nginx)   Dec  7 10:15:30 (syslog)
//   07.12.2026 10:15:30        081109 203615 (yyMMdd HHmmss, HDFS)
//   I1207 10:15:30.123456 (glog)   1765102530 / 1765102530123 (Unix time)
//   10:15:30.123 at the very start (logback): a time of day without a date,
//   kept as that time on 1970-01-01 (see is_time_of_day)
//
// Times are kept as written: an offset or "Z" is not applied, so lines from
// one log compare correctly and --since/--until take the same clock as the
// log. Formats without a year (syslog, glog) get `default_year`.
//
// Values are milliseconds since 1970-01-01 00:00 of that clock.

#include <cstddef>
#include <cstdint>
#include <string>

namespace fastlog::inspect {

constexpr int64_t kNoTime = INT64_MIN;
constexpr int64_t kMsPerDay = 86400000;

// A time from a log that writes only the time of day (on day 0).
constexpr bool is_time_of_day(int64_t t) noexcept { return t >= 0 && t < kMsPerDay; }

// --since/--until for such a time: compared by time of day.
constexpr int64_t time_of_day(int64_t t) noexcept { return t == kNoTime ? t : ((t % kMsPerDay) + kMsPerDay) % kMsPerDay; }

// Timestamp near the start of the line, or kNoTime.
int64_t parse_line_time(const char* p, size_t n, int default_year) noexcept;

// Cheap test used to find where a new log entry starts: does the line
// begin with something shaped like a timestamp? (No full parse.)
bool starts_like_time(const char* p, size_t n) noexcept;

// --since / --until values: "2026-12-07", "2026-12-07 10:15", "10:15" (today),
// "-30m" / "-2h" / "-1d" (relative to `now_ms`, in the log's clock: local
// time). Returns kNoTime if not understood.
int64_t parse_user_time(const std::string& s, int64_t now_ms, bool end_of_range) noexcept;

// "2026-12-07 10:15:30" (or with .mmm when ms != 0).
std::string format_time(int64_t ms, bool with_ms = false);

// Days since 1970-01-01 for a civil date.
int64_t days_from_civil(int y, unsigned m, unsigned d) noexcept;

// Local wall-clock "now" in ms, as the logs would write it.
int64_t local_now_ms() noexcept;
int current_year() noexcept;

} // namespace fastlog::inspect
