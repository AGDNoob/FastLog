#include "timestamp.hpp"

#include <cstdio>
#include <cstring>
#include <ctime>

namespace fastlog::inspect {

namespace {

inline bool dig(char c) noexcept { return c >= '0' && c <= '9'; }

// Reads exactly `w` digits at p[i].
inline bool num(const char* p, size_t n, size_t& i, int w, int& v) noexcept {
    if (i + static_cast<size_t>(w) > n) return false;
    int x = 0;
    for (int k = 0; k < w; ++k) {
        const char c = p[i + static_cast<size_t>(k)];
        if (!dig(c)) return false;
        x = x * 10 + (c - '0');
    }
    i += static_cast<size_t>(w);
    v = x;
    return true;
}

// 1 or 2 digits.
inline bool num12(const char* p, size_t n, size_t& i, int& v) noexcept {
    if (i >= n || !dig(p[i])) return false;
    v = p[i++] - '0';
    if (i < n && dig(p[i])) v = v * 10 + (p[i++] - '0');
    return true;
}

int month_of(const char* p, size_t n, size_t i) noexcept {
    static const char* const kMon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    if (i + 3 > n) return 0;
    for (int m = 0; m < 12; ++m) {
        const char* s = kMon[m];
        if ((p[i] == s[0] || p[i] == s[0] + 32) && (p[i + 1] | 0x20) == s[1] && (p[i + 2] | 0x20) == s[2]) return m + 1;
    }
    return 0;
}

bool valid(int y, int mo, int d, int h, int mi, int s) noexcept {
    return y >= 1970 && y <= 2200 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31 && h >= 0 && h <= 23 && mi >= 0 &&
           mi <= 59 && s >= 0 && s <= 60;
}

int64_t make(int y, int mo, int d, int h, int mi, int s, int ms) noexcept {
    return (days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * 86400 + h * 3600 + mi * 60 + s) *
               1000 +
           ms;
}

// "hh:mm[:ss[.fff]]" at p[i]; seconds and fraction optional.
bool clock(const char* p, size_t n, size_t& i, int& h, int& mi, int& s, int& ms, bool need_seconds) noexcept {
    s = ms = 0;
    if (!num(p, n, i, 2, h) || i >= n || p[i] != ':') return false;
    ++i;
    if (!num(p, n, i, 2, mi)) return false;
    if (i < n && p[i] == ':') {
        ++i;
        if (!num(p, n, i, 2, s)) return false;
        if (i + 1 < n && (p[i] == '.' || p[i] == ',') && dig(p[i + 1])) {
            ++i;
            int digits = 0;
            while (i < n && dig(p[i])) {
                if (digits < 3) ms = ms * 10 + (p[i] - '0');
                ++digits;
                ++i;
            }
            while (digits < 3) {
                ms *= 10;
                ++digits;
            }
        }
    } else if (need_seconds) {
        return false;
    }
    return true;
}

inline bool end_ok(const char* p, size_t n, size_t i) noexcept { return i >= n || !dig(p[i]); }

// 2026-12-07[T ]10:15:30.123 / 2026/12/07 10:15
int64_t iso(const char* p, size_t n, size_t i) noexcept {
    int y, mo, d, h = 0, mi = 0, s = 0, ms = 0;
    if (!num(p, n, i, 4, y) || i >= n || (p[i] != '-' && p[i] != '/')) return kNoTime;
    const char sep = p[i++];
    if (!num(p, n, i, 2, mo) || i >= n || p[i] != sep) return kNoTime;
    ++i;
    if (!num(p, n, i, 2, d)) return kNoTime;
    if (i + 1 < n && (p[i] == 'T' || p[i] == ' ' || p[i] == '_') && dig(p[i + 1])) {
        size_t j = i + 1;
        if (!clock(p, n, j, h, mi, s, ms, false)) return kNoTime;
        i = j;
    } else if (!end_ok(p, n, i)) {
        return kNoTime;
    }
    if (!valid(y, mo, d, h, mi, s)) return kNoTime;
    return make(y, mo, d, h, mi, s, ms);
}

// 07/Dec/2026:10:15:30 (Apache), 07-Dec-2026 10:15:30 (PHP, Tomcat),
// 07 Dec 2026 10:15:30 (RFC 2822)
int64_t apache(const char* p, size_t n, size_t i) noexcept {
    int d, y, h, mi, s, ms;
    if (!num12(p, n, i, d) || i >= n || (p[i] != '/' && p[i] != '-' && p[i] != ' ')) return kNoTime;
    const char sep = p[i++];
    const int mo = month_of(p, n, i);
    if (!mo) return kNoTime;
    i += 3;
    if (i >= n || p[i] != sep) return kNoTime;
    ++i;
    if (!num(p, n, i, 4, y) || i >= n || (p[i] != ':' && p[i] != ' ')) return kNoTime;
    ++i;
    if (!clock(p, n, i, h, mi, s, ms, true) || !valid(y, mo, d, h, mi, s)) return kNoTime;
    return make(y, mo, d, h, mi, s, ms);
}

// 12-07 10:15:30.123 (Android logcat; only at the start of a line)
int64_t month_day(const char* p, size_t n, int year) noexcept {
    size_t i = 0;
    int mo, d, h, mi, s, ms;
    if (!num(p, n, i, 2, mo) || i >= n || p[i] != '-') return kNoTime;
    ++i;
    if (!num(p, n, i, 2, d) || i >= n || p[i] != ' ') return kNoTime;
    ++i;
    if (!clock(p, n, i, h, mi, s, ms, true) || !valid(year, mo, d, h, mi, s)) return kNoTime;
    return make(year, mo, d, h, mi, s, ms);
}

// 07.12.2026 10:15[:30]
int64_t dotted(const char* p, size_t n, size_t i) noexcept {
    int d, mo, y, h = 0, mi = 0, s = 0, ms = 0;
    if (!num12(p, n, i, d) || i >= n || p[i] != '.') return kNoTime;
    ++i;
    if (!num12(p, n, i, mo) || i >= n || p[i] != '.') return kNoTime;
    ++i;
    if (!num(p, n, i, 4, y)) return kNoTime;
    if (i + 1 < n && (p[i] == ' ' || p[i] == ',') && dig(p[i + 1])) {
        ++i;
        if (!clock(p, n, i, h, mi, s, ms, false)) return kNoTime;
    } else if (!end_ok(p, n, i)) {
        return kNoTime;
    }
    if (!valid(y, mo, d, h, mi, s)) return kNoTime;
    return make(y, mo, d, h, mi, s, ms);
}

// 081109 203615 (HDFS)
int64_t compact(const char* p, size_t n, size_t i) noexcept {
    int yy, mo, d, h, mi, s;
    if (!num(p, n, i, 2, yy) || !num(p, n, i, 2, mo) || !num(p, n, i, 2, d)) return kNoTime;
    if (i >= n || p[i] != ' ') return kNoTime;
    ++i;
    if (!num(p, n, i, 2, h) || !num(p, n, i, 2, mi) || !num(p, n, i, 2, s) || !end_ok(p, n, i)) return kNoTime;
    const int y = yy < 70 ? 2000 + yy : 1900 + yy;
    if (!valid(y, mo, d, h, mi, s)) return kNoTime;
    return make(y, mo, d, h, mi, s, 0);
}

// Dec  7 10:15:30 (syslog)
int64_t syslog(const char* p, size_t n, size_t i, int year) noexcept {
    const int mo = month_of(p, n, i);
    if (!mo) return kNoTime;
    i += 3;
    if (i >= n || p[i] != ' ') return kNoTime;
    while (i < n && p[i] == ' ') ++i;
    int d, h, mi, s, ms;
    if (!num12(p, n, i, d) || i >= n || p[i] != ' ') return kNoTime;
    ++i;
    if (!clock(p, n, i, h, mi, s, ms, true)) return kNoTime;
    // "Wed May 01 10:00:00 2024" (ctime, Apache error log): the year follows.
    int y;
    size_t j = i + 1;
    if (i < n && p[i] == ' ' && num(p, n, j, 4, y) && end_ok(p, n, j) && y >= 1970) year = y;
    if (!valid(year, mo, d, h, mi, s)) return kNoTime;
    return make(year, mo, d, h, mi, s, ms);
}

// I1207 10:15:30.123456 (glog)
int64_t glog(const char* p, size_t n, int year) noexcept {
    if (n < 15 || !std::strchr("IWEF", p[0])) return kNoTime;
    size_t i = 1;
    int mo, d, h, mi, s, ms;
    if (!num(p, n, i, 2, mo) || !num(p, n, i, 2, d) || i >= n || p[i] != ' ') return kNoTime;
    ++i;
    if (!clock(p, n, i, h, mi, s, ms, true) || !valid(year, mo, d, h, mi, s)) return kNoTime;
    return make(year, mo, d, h, mi, s, ms);
}

// 10:15:30[.123] with no date (logback's default pattern): a time on day 0
// (1970-01-01), which format_time() prints without a date.
int64_t day_time(const char* p, size_t n, size_t i) noexcept {
    int h, mi, s, ms;
    if (!clock(p, n, i, h, mi, s, ms, true) || !valid(1970, 1, 1, h, mi, s)) return kNoTime;
    if (i < n && (dig(p[i]) || p[i] == ':' || p[i] == '-' || p[i] == '/')) return kNoTime;
    return make(1970, 1, 1, h, mi, s, ms);
}

// 10 digits (seconds) or 13 (milliseconds), 2000..2100.
int64_t epoch(const char* p, size_t n, size_t i) noexcept {
    size_t j = i;
    int64_t v = 0;
    while (j < n && dig(p[j]) && j - i < 14) v = v * 10 + (p[j++] - '0');
    const size_t len = j - i;
    if (j < n && dig(p[j])) return kNoTime;
    if (len == 10 && v >= 946684800 && v < 4102444800) {
        int ms = 0;
        if (j + 1 < n && p[j] == '.' && dig(p[j + 1])) {
            ++j;
            for (int k = 0; k < 3; ++k) ms = ms * 10 + (j < n && dig(p[j]) ? p[j++] - '0' : 0);
        }
        return v * 1000 + ms;
    }
    if (len == 13 && v >= 946684800000 && v < 4102444800000) return v;
    return kNoTime;
}

} // anonymous namespace

int64_t days_from_civil(int y, unsigned m, unsigned d) noexcept {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

int64_t parse_line_time(const char* p, size_t n, int default_year) noexcept {
    if (n == 0) return kNoTime;
    if (n > 15 && (p[0] == 'I' || p[0] == 'W' || p[0] == 'E' || p[0] == 'F') && dig(p[1])) {
        const int64_t t = glog(p, n, default_year);
        if (t != kNoTime) return t;
    }
    if (n > 13 && dig(p[0]) && p[2] == '-' && p[5] == ' ') {
        const int64_t t = month_day(p, n, default_year);
        if (t != kNoTime) return t;
    }
    const size_t lim = n < 64 ? n : 64;
    int tries = 0;
    for (size_t i = 0; i < lim && tries < 6; ++i) {
        const char c = p[i];
        bool boundary = i == 0 || !(dig(p[i - 1]) || ((p[i - 1] | 0x20) >= 'a' && (p[i - 1] | 0x20) <= 'z'));
        if (!boundary && p[i - 1] == 'm') {
            // right after a color code: "\x1b[2m2026-12-07 ..."
            for (size_t k = i - 1; k > 0 && i - k < 8; --k) {
                if (p[k - 1] == '\x1b' && p[k] == '[') {
                    boundary = true;
                    break;
                }
                if (!dig(p[k - 1]) && p[k - 1] != ';' && p[k - 1] != '[') break;
            }
        }
        if (!boundary) continue;
        if (dig(c)) {
            ++tries;
            int64_t t;
            if ((t = iso(p, n, i)) != kNoTime) return t;
            if ((t = apache(p, n, i)) != kNoTime) return t;
            if ((t = dotted(p, n, i)) != kNoTime) return t;
            if (i == 0 && (t = compact(p, n, i)) != kNoTime) return t;
            if (i == 0 || p[i - 1] == '[' || p[i - 1] == '=' || (p[i - 1] == ':' && i >= 2 && p[i - 2] == '"')) {
                if ((t = epoch(p, n, i)) != kNoTime) return t;
            }
            if ((i == 0 || (i == 1 && p[0] == '[')) && (t = day_time(p, n, i)) != kNoTime) return t;
        } else if (c >= 'A' && c <= 'S' && month_of(p, n, i)) {
            ++tries;
            const int64_t t = syslog(p, n, i, default_year);
            if (t != kNoTime) return t;
        }
    }
    return kNoTime;
}

bool starts_like_time(const char* p, size_t n) noexcept {
    size_t i = 0;
    if (n && p[0] == '[') i = 1;
    if (i + 1 < n && dig(p[i]) && dig(p[i + 1])) return true;
    if (i + 3 < n && month_of(p, n, i) && p[i + 3] == ' ') return true;
    if (n > 5 && std::strchr("IWEF", p[0]) && dig(p[1]) && dig(p[2]) && dig(p[3]) && dig(p[4])) return true;
    return false;
}

int64_t local_now_ms() noexcept {
    const std::time_t t = std::time(nullptr);
    const std::tm* tm = std::localtime(&t); // called once, at startup
    if (!tm) return static_cast<int64_t>(t) * 1000;
    return make(tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec, 0);
}

int current_year() noexcept {
    const std::time_t t = std::time(nullptr);
    const std::tm* tm = std::localtime(&t);
    return tm ? tm->tm_year + 1900 : 2026;
}

int64_t parse_user_time(const std::string& s, int64_t now_ms, bool end_of_range) noexcept {
    if (s.empty()) return kNoTime;
    if (s == "now") return now_ms;
    if (s[0] == '-' && s.size() >= 3) { // -30m, -2h, -1d, -45s
        int64_t v = 0;
        size_t i = 1;
        while (i < s.size() && dig(s[i])) v = v * 10 + (s[i++] - '0');
        if (i + 1 != s.size() || i == 1) return kNoTime;
        const int64_t unit = s[i] == 's' ? 1000 : s[i] == 'm' ? 60000 : s[i] == 'h' ? 3600000 : s[i] == 'd' ? kMsPerDay : 0;
        if (!unit) return kNoTime;
        return now_ms - v * unit;
    }
    const char* p = s.c_str();
    const size_t n = s.size();
    // "10:15[:30]": today
    if (n >= 5 && dig(p[0]) && dig(p[1]) && p[2] == ':') {
        size_t i = 0;
        int h, mi, sec, ms;
        if (!clock(p, n, i, h, mi, sec, ms, false) || i != n || h > 23 || mi > 59 || sec > 60) return kNoTime;
        const int64_t day = now_ms >= 0 ? now_ms / kMsPerDay : (now_ms - kMsPerDay + 1) / kMsPerDay;
        return day * kMsPerDay + (h * 3600 + mi * 60 + sec) * 1000 + (end_of_range && n == 5 ? 59999 : 0);
    }
    int64_t t = iso(p, n, 0);
    if (t == kNoTime) t = dotted(p, n, 0);
    if (t == kNoTime) return kNoTime;
    if (end_of_range) {
        if (n == 10) t += kMsPerDay - 1;          // a whole day
        else if (n == 16) t += 59999;             // a whole minute
    }
    return t;
}

std::string format_time(int64_t ms, bool with_ms) {
    if (ms == kNoTime) return "";
    if (is_time_of_day(ms)) { // a log with times but no dates
        char buf[24];
        const int h = static_cast<int>(ms / 3600000), mi = static_cast<int>(ms / 60000 % 60),
                  s = static_cast<int>(ms / 1000 % 60);
        if (with_ms) std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d", h, mi, s, static_cast<int>(ms % 1000));
        else std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h, mi, s);
        return buf;
    }
    int64_t days = ms >= 0 ? ms / kMsPerDay : (ms - kMsPerDay + 1) / kMsPerDay;
    int64_t rem = ms - days * kMsPerDay;
    // civil_from_days
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(days - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int y = static_cast<int>(yoe) + static_cast<int>(era) * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
    const int h = static_cast<int>(rem / 3600000), mi = static_cast<int>(rem / 60000 % 60), s = static_cast<int>(rem / 1000 % 60);
    char buf[48];
    if (with_ms) {
        std::snprintf(buf, sizeof(buf), "%04d-%02u-%02u %02d:%02d:%02d.%03d", y, m, d, h, mi, s, static_cast<int>(rem % 1000));
    } else {
        std::snprintf(buf, sizeof(buf), "%04d-%02u-%02u %02d:%02d:%02d", y, m, d, h, mi, s);
    }
    return buf;
}

} // namespace fastlog::inspect
