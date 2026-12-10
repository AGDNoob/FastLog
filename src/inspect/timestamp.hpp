#pragma once

// timestamps near the start of a line (first 64 bytes). iso, apache/nginx,
// syslog, 07.12.2026, HDFS yyMMdd, glog, unix s/ms, logback time-only.
// offsets/Z are NOT applied, lines of one log compare fine that way and
// --since uses the same clock. no year -> default_year. values are ms since 1970

#include <cstddef>
#include <cstdint>
#include <string>

namespace fastlog::inspect {

constexpr int64_t kNoTime = INT64_MIN;
constexpr int64_t kMsPerDay = 86400000;

// time-of-day only logs (day 0)
constexpr bool is_time_of_day(int64_t t) noexcept { return t >= 0 && t < kMsPerDay; }

constexpr int64_t time_of_day(int64_t t) noexcept { return t == kNoTime ? t : ((t % kMsPerDay) + kMsPerDay) % kMsPerDay; }

int64_t parse_line_time(const char* p, size_t n, int default_year) noexcept;

// cheap, no full parse. used to find where entries start
bool starts_like_time(const char* p, size_t n) noexcept;

// "2026-12-07", "2026-12-07 10:15", "10:15", "-30m" "-2h" "-1d"
int64_t parse_user_time(const std::string& s, int64_t now_ms, bool end_of_range) noexcept;

std::string format_time(int64_t ms, bool with_ms = false);

int64_t days_from_civil(int y, unsigned m, unsigned d) noexcept;

int64_t local_now_ms() noexcept;
int current_year() noexcept;

} // namespace fastlog::inspect
