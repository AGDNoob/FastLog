#pragma once

#include "types.hpp"

namespace fastlog::kernel::utf16 {

// Scanner for UTF-16 text (LE or BE), e.g. the Unicode logs many Windows
// tools write. The byte kernels would see every ASCII character followed
// by a NUL byte and report nonsense (one "line" per 0x0A byte, NUL bytes
// as content, ...), so UTF-16 gets its own code-unit based pass.
//
// Units: line lengths are in CHARACTERS (code points; a surrogate pair is
// one character), since byte counts are meaningless for UTF-16. ascii_chars
// counts code units < 0x80, non_ascii_chars counts code points >= 0x80,
// invalid_sequences counts unpaired surrogates plus a dangling odd byte.
//
// Scalar on purpose: UTF-16 files are rare and usually small, and this
// keeps the logic trivially auditable. Streaming like the byte kernels.
struct State {
    uint64_t open_line_chars = 0;
    uint16_t prev_unit = 0;
    bool pending_high = false;  // previous unit was a high surrogate
    bool has_odd = false;       // a piece ended in the middle of a code unit
    unsigned char odd = 0;
};

namespace detail {

inline void close_line(ScanResult& r, State& st) noexcept {
    uint64_t len = st.open_line_chars;
    if (len > 0 && st.prev_unit == '\r') {
        r.crlf_count++;
        len--;
    } else {
        r.lf_count++;
    }
    r.line_length_sum += len;
    if (len > r.max_line_length) r.max_line_length = len;
    if (len == 0) r.empty_lines++;
    r.lines++;
    st.open_line_chars = 0;
}

inline void unit(ScanResult& r, State& st, uint16_t u) noexcept {
    if (st.pending_high) {
        st.pending_high = false;
        if (u >= 0xDC00 && u <= 0xDFFF) { st.prev_unit = u; return; } // pair complete, already counted
        r.invalid_sequences++;                                       // unpaired high surrogate
    }
    if (u >= 0xD800 && u <= 0xDBFF) {
        st.pending_high = true;
        r.non_ascii_chars++;
        st.open_line_chars++;
        st.prev_unit = u;
        return;
    }
    if (u >= 0xDC00 && u <= 0xDFFF) r.invalid_sequences++; // unpaired low surrogate (still a "character")

    switch (u) {
        case ',': r.delimiters[0]++; break;
        case ';': r.delimiters[1]++; break;
        case ':': r.delimiters[2]++; break;
        case '=': r.delimiters[3]++; break;
        case '\t': r.delimiters[4]++; break;
        case '|': r.delimiters[5]++; break;
        case ' ': r.delimiters[6]++; break;
        default: break;
    }
    if (u < 0x80) r.ascii_chars++; else r.non_ascii_chars++;
    if (u == '\n') close_line(r, st);
    else st.open_line_chars++;
    st.prev_unit = u;
}

} // namespace detail

inline void scan(const unsigned char* p, size_t len, bool big_endian, ScanResult& r, State& st) noexcept {
    size_t i = 0;
    if (st.has_odd && len > 0) {
        uint16_t u = big_endian ? static_cast<uint16_t>((st.odd << 8) | p[0])
                                : static_cast<uint16_t>(st.odd | (p[0] << 8));
        st.has_odd = false;
        detail::unit(r, st, u);
        i = 1;
    }
    if (big_endian) {
        for (; i + 2 <= len; i += 2) detail::unit(r, st, static_cast<uint16_t>((p[i] << 8) | p[i + 1]));
    } else {
        for (; i + 2 <= len; i += 2) detail::unit(r, st, static_cast<uint16_t>(p[i] | (p[i + 1] << 8)));
    }
    if (i < len) {
        st.has_odd = true;
        st.odd = p[i];
    }
}

inline void finish(ScanResult& r, State& st) noexcept {
    if (st.pending_high) { r.invalid_sequences++; st.pending_high = false; }
    if (st.has_odd) { r.invalid_sequences++; st.has_odd = false; }
    if (st.open_line_chars > 0) {
        uint64_t len = st.open_line_chars;
        if (st.prev_unit == '\r') len--;
        r.lines++;
        r.line_length_sum += len;
        if (len > r.max_line_length) r.max_line_length = len;
        if (len == 0) r.empty_lines++;
        st.open_line_chars = 0;
    }
}

} // namespace fastlog::kernel::utf16
