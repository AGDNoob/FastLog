#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace fastlog::kernel {

// stats for one stream (file or chunk). line lengths are BYTES without the
// terminator, except utf16.hpp which counts chars (bytes make no sense there)
struct ScanResult {
    uint64_t lines = 0;
    uint64_t empty_lines = 0;
    uint64_t line_length_sum = 0;
    uint64_t max_line_length = 0;
    uint64_t crlf_count = 0;
    uint64_t lf_count = 0; // '\n' without '\r'
    uint64_t ascii_chars = 0; // utf16: code units
    uint64_t non_ascii_chars = 0;
    uint64_t utf8_continuation = 0;
    uint64_t invalid_sequences = 0;
    // same order as ChunkStats::delimiters
    std::array<uint64_t, 7> delimiters{};

    void merge(const ScanResult& o) noexcept {
        lines += o.lines;
        empty_lines += o.empty_lines;
        line_length_sum += o.line_length_sum;
        if (o.max_line_length > max_line_length) max_line_length = o.max_line_length;
        crlf_count += o.crlf_count;
        lf_count += o.lf_count;
        ascii_chars += o.ascii_chars;
        non_ascii_chars += o.non_ascii_chars;
        utf8_continuation += o.utf8_continuation;
        invalid_sequences += o.invalid_sequences;
        for (int i = 0; i < 7; ++i) delimiters[i] += o.delimiters[i];
    }

    bool operator==(const ScanResult& o) const noexcept {
        return lines == o.lines && empty_lines == o.empty_lines &&
               line_length_sum == o.line_length_sum && max_line_length == o.max_line_length &&
               crlf_count == o.crlf_count && lf_count == o.lf_count &&
               ascii_chars == o.ascii_chars && non_ascii_chars == o.non_ascii_chars &&
               utf8_continuation == o.utf8_continuation && invalid_sequences == o.invalid_sequences &&
               delimiters == o.delimiters;
    }
    bool operator!=(const ScanResult& o) const noexcept { return !(*this == o); }
};

// carried between scan() calls so lines/CRLF/utf-8 sequences can straddle blocks
struct ScanState {
    uint64_t open_line_bytes = 0;
    unsigned char prev_byte = 0; // CRLF across pieces
    // next allowed range is narrower after E0/ED/F0/F4 (overlongs, surrogates)
    uint8_t utf8_need = 0;
    uint8_t utf8_lo = 0x80;
    uint8_t utf8_hi = 0xBF;
};

namespace detail {

// strict, RFC 3629. each maximal invalid subpart counts once
inline void utf8_step(ScanState& st, ScanResult& r, unsigned char c) noexcept {
    if (st.utf8_need) {
        if (c >= st.utf8_lo && c <= st.utf8_hi) {
            --st.utf8_need;
            st.utf8_lo = 0x80;
            st.utf8_hi = 0xBF;
            return;
        }
        r.invalid_sequences++;
        st.utf8_need = 0;
        st.utf8_lo = 0x80;
        st.utf8_hi = 0xBF;
    }
    if (c < 0x80) return;
    if (c >= 0xC2 && c <= 0xDF) { st.utf8_need = 1; return; }
    if (c == 0xE0) { st.utf8_need = 2; st.utf8_lo = 0xA0; return; }
    if (c == 0xED) { st.utf8_need = 2; st.utf8_hi = 0x9F; return; }
    if (c >= 0xE1 && c <= 0xEF) { st.utf8_need = 2; return; }
    if (c == 0xF0) { st.utf8_need = 3; st.utf8_lo = 0x90; return; }
    if (c >= 0xF1 && c <= 0xF3) { st.utf8_need = 3; return; }
    if (c == 0xF4) { st.utf8_need = 3; st.utf8_hi = 0x8F; return; }
    r.invalid_sequences++; // bad lead byte
}

// only visits the non-ascii bytes. an ascii byte in between shows up as a gap
// in positions. same result as utf8_step on every byte, just way less work
inline void utf8_block_masked(ScanState& st, ScanResult& r, const unsigned char* p, uint64_t hi_mask,
                              unsigned width) noexcept {
    unsigned expect = 0;
    while (hi_mask) {
        const unsigned pos = static_cast<unsigned>(__builtin_ctzll(hi_mask));
        if (st.utf8_need && pos != expect) { // ascii byte cut it short
            r.invalid_sequences++;
            st.utf8_need = 0;
            st.utf8_lo = 0x80;
            st.utf8_hi = 0xBF;
        }
        utf8_step(st, r, p[pos]);
        expect = pos + 1;
        hi_mask &= hi_mask - 1;
    }
    if (st.utf8_need && expect != width) {
        r.invalid_sequences++;
        st.utf8_need = 0;
        st.utf8_lo = 0x80;
        st.utf8_hi = 0xBF;
    }
}

// line_start can be negative (line started in the previous piece)
inline void close_line(ScanResult& r, const char* data, size_t pos, int64_t& line_start,
                       unsigned char prev_piece_byte) noexcept {
    uint64_t len = static_cast<uint64_t>(static_cast<int64_t>(pos) - line_start);
    unsigned char before = pos ? static_cast<unsigned char>(data[pos - 1]) : prev_piece_byte;
    if (len > 0 && before == '\r') {
        r.crlf_count++;
        len--;
    } else {
        r.lf_count++;
    }
    r.line_length_sum += len;
    if (len > r.max_line_length) r.max_line_length = len;
    if (len == 0) r.empty_lines++;
    r.lines++;
    line_start = static_cast<int64_t>(pos) + 1;
}

// reference semantics, also the SIMD tail loop
inline void scan_bytes(const char* data, size_t from, size_t len, ScanResult& r, ScanState& st,
                       int64_t& line_start, unsigned char prev_piece_byte) noexcept {
    for (size_t i = from; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        switch (c) {
            case ',': r.delimiters[0]++; break;
            case ';': r.delimiters[1]++; break;
            case ':': r.delimiters[2]++; break;
            case '=': r.delimiters[3]++; break;
            case '\t': r.delimiters[4]++; break;
            case '|': r.delimiters[5]++; break;
            case ' ': r.delimiters[6]++; break;
            case '\n': close_line(r, data, i, line_start, prev_piece_byte); break;
            default: break;
        }
        if (c >= 0x80) {
            r.non_ascii_chars++;
            if (c < 0xC0) r.utf8_continuation++;
        }
        if (c >= 0x80 || st.utf8_need) utf8_step(st, r, c);
    }
}

inline void end_piece(const char* data, size_t len, ScanResult& r, ScanState& st, int64_t line_start,
                      uint64_t non_ascii_before) noexcept {
    r.ascii_chars += len - (r.non_ascii_chars - non_ascii_before);
    st.open_line_bytes = static_cast<uint64_t>(static_cast<int64_t>(len) - line_start);
    if (len) st.prev_byte = static_cast<unsigned char>(data[len - 1]);
}

} // namespace detail

// call once per stream. lone '\r' at EOF isn't counted in the length
inline void finish(ScanResult& r, ScanState& st) noexcept {
    if (st.utf8_need) {
        r.invalid_sequences++;
        st.utf8_need = 0;
        st.utf8_lo = 0x80;
        st.utf8_hi = 0xBF;
    }
    if (st.open_line_bytes > 0) {
        uint64_t len = st.open_line_bytes;
        if (st.prev_byte == '\r') len--;
        r.lines++;
        r.line_length_sum += len;
        if (len > r.max_line_length) r.max_line_length = len;
        if (len == 0) r.empty_lines++;
        st.open_line_bytes = 0;
    }
}

enum class Kernel : uint8_t { Scalar, SSE2, AVX2 };

inline const char* kernel_name(Kernel k) noexcept {
    switch (k) {
        case Kernel::Scalar: return "scalar";
        case Kernel::SSE2: return "sse2";
        case Kernel::AVX2: return "avx2";
    }
    return "unknown";
}

} // namespace fastlog::kernel
