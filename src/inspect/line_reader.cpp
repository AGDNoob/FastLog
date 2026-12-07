#include "line_reader.hpp"

#include <algorithm>
#include <cstring>

namespace fastlog::inspect {

namespace {
constexpr size_t kWindowBytes = 256 * 1024;
}

uint32_t cp1252_to_unicode(unsigned char c) noexcept {
    static const uint16_t k80[32] = {
        0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
        0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD, 0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
        0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178,
    };
    if (c >= 0x80 && c < 0xA0) return k80[c - 0x80];
    return c;
}

void append_utf8(std::string& s, uint32_t cp) {
    if (cp < 0x80) {
        s += static_cast<char>(cp);
    } else if (cp < 0x800) {
        s += static_cast<char>(0xC0 | (cp >> 6));
        s += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        s += static_cast<char>(0xE0 | (cp >> 12));
        s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        s += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        s += static_cast<char>(0xF0 | (cp >> 18));
        s += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        s += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

bool LineReader::open(const std::filesystem::path& path, SourceEncoding enc, uint64_t data_start) {
    if (!f_.open(platform::native_path(path))) return false;
    enc_ = enc;
    size_ = f_.size();
    data_start_ = data_start;
    unit_ = (enc == SourceEncoding::Utf16LE || enc == SourceEncoding::Utf16BE) ? 2 : 1;
    win_.resize(kWindowBytes);
    win_len_ = 0;
    return true;
}

int LineReader::byte_at(uint64_t pos) {
    if (pos >= size_) return -1;
    if (pos < win_off_ || pos >= win_off_ + win_len_) {
        // Mostly ahead of pos (lines are read forwards), some behind for
        // prev_line_start.
        uint64_t start = pos >= kWindowBytes / 8 ? pos - kWindowBytes / 8 : 0;
        start -= start % 2; // keep UTF-16 units aligned (data starts at an even offset)
        win_off_ = start;
        win_len_ = f_.read_at(start, win_.data(), static_cast<size_t>(std::min<uint64_t>(kWindowBytes, size_ - start)));
        if (pos >= win_off_ + win_len_) return -1;
    }
    return static_cast<unsigned char>(win_[static_cast<size_t>(pos - win_off_)]);
}

uint32_t LineReader::unit_at(uint64_t pos) {
    const int a = byte_at(pos), b = byte_at(pos + 1);
    if (a < 0 || b < 0) return 0xFFFFFFFF;
    return enc_ == SourceEncoding::Utf16BE ? (uint32_t(a) << 8 | uint32_t(b)) : (uint32_t(b) << 8 | uint32_t(a));
}

namespace {

bool valid_utf8(const std::string& s) noexcept {
    const auto* p = reinterpret_cast<const unsigned char*>(s.data());
    const size_t n = s.size();
    for (size_t i = 0; i < n;) {
        const unsigned c = p[i];
        if (c < 0x80) {
            ++i;
            continue;
        }
        size_t len;
        uint32_t min;
        if (c >= 0xC2 && c <= 0xDF) { len = 2; min = 0x80; }
        else if (c >= 0xE0 && c <= 0xEF) { len = 3; min = 0x800; }
        else if (c >= 0xF0 && c <= 0xF4) { len = 4; min = 0x10000; }
        else return false;
        if (i + len > n) return false;
        uint32_t cp = c & (0x7F >> len);
        for (size_t k = 1; k < len; ++k) {
            if ((p[i + k] & 0xC0) != 0x80) return false;
            cp = cp << 6 | (p[i + k] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) return false;
        i += len;
    }
    return true;
}

} // namespace

std::string LineReader::text_at(uint64_t offset, size_t max_source_bytes, bool* truncated) {
    std::string s;
    if (truncated) *truncated = false;
    const uint64_t limit = std::min<uint64_t>(size_, offset + max_source_bytes);
    if (unit_ == 1) {
        // Whole runs out of the window at a time.
        uint64_t pos = offset;
        while (pos < limit) {
            if (byte_at(pos) < 0) break; // loads the window holding pos
            const size_t at = static_cast<size_t>(pos - win_off_);
            const size_t avail = static_cast<size_t>(std::min<uint64_t>(win_len_ - at, limit - pos));
            const char* b = win_.data() + at;
            const void* nl = std::memchr(b, '\n', avail);
            const size_t k = nl ? static_cast<size_t>(static_cast<const char*>(nl) - b) : avail;
            if (enc_ == SourceEncoding::EightBit) {
                for (size_t i = 0; i < k; ++i) {
                    const unsigned char c = static_cast<unsigned char>(b[i]);
                    if (c >= 0x80) append_utf8(s, cp1252_to_unicode(c));
                    else s += static_cast<char>(c);
                }
            } else {
                s.append(b, k);
            }
            pos += k;
            if (nl) break;
        }
        if (pos == limit && limit < size_ && byte_at(pos) != '\n' && truncated) *truncated = true;
    } else {
        uint64_t pos = offset;
        uint32_t high = 0;
        for (; pos + 1 < size_ && pos < limit; pos += 2) {
            const uint32_t u = unit_at(pos);
            if (u == '\n') break;
            if (u >= 0xD800 && u < 0xDC00) {
                if (high) append_utf8(s, 0xFFFD);
                high = u;
                continue;
            }
            if (u >= 0xDC00 && u < 0xE000) {
                append_utf8(s, high ? 0x10000 + ((high - 0xD800) << 10) + (u - 0xDC00) : 0xFFFD);
                high = 0;
                continue;
            }
            if (high) { append_utf8(s, 0xFFFD); high = 0; }
            append_utf8(s, u);
        }
        if (high) append_utf8(s, 0xFFFD);
        if (pos >= limit && pos + 1 < size_ && unit_at(pos) != '\n' && truncated) *truncated = true;
    }
    if (enc_ == SourceEncoding::Auto && !valid_utf8(s)) {
        std::string t;
        t.reserve(s.size() + 16);
        for (unsigned char c : s) {
            if (c >= 0x80) append_utf8(t, cp1252_to_unicode(c));
            else t += static_cast<char>(c);
        }
        s.swap(t);
    }
    if (!s.empty() && s.back() == '\r') s.pop_back();
    return s;
}

uint64_t LineReader::next_line_start(uint64_t offset) {
    for (uint64_t pos = offset; pos + unit_ <= size_; pos += unit_) {
        if (is_newline_at(pos)) {
            const uint64_t next = pos + unit_;
            return next + unit_ <= size_ ? next : kNone; // nothing after the last line break
        }
    }
    return kNone;
}

uint64_t LineReader::prev_line_start(uint64_t offset) {
    if (offset <= data_start_) return kNone;
    // offset - unit_ is the previous line's line break; search before it.
    uint64_t pos = offset - unit_;
    while (pos > data_start_) {
        pos -= unit_;
        if (is_newline_at(pos)) return pos + unit_;
    }
    return data_start_;
}

} // namespace fastlog::inspect
