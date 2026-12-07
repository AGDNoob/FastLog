#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace fastlog::kernel {

// Accumulated statistics for one contiguous byte stream (a whole file, or
// one newline-snapped chunk of it). Produced by feeding the stream through
// a kernel's scan() in any number of pieces (see ScanState) and then
// calling finish() once at the end of the stream.
//
// Line lengths are measured in BYTES, excluding the line terminator
// ("\n" or "\r\n"). That is the conventional unit for log tooling, and it
// stays meaningful for files that aren't valid UTF-8 (a code-point based
// length would silently be wrong for Latin-1/CP1252 files). The UTF-16
// scanner (utf16.hpp) is the one exception: there, byte counts are
// meaningless, so its lengths are in characters (code points).
struct ScanResult {
    uint64_t lines = 0;
    uint64_t empty_lines = 0;
    uint64_t line_length_sum = 0;
    uint64_t max_line_length = 0;
    uint64_t crlf_count = 0;
    uint64_t lf_count = 0;           // '\n' not preceded by '\r'
    uint64_t ascii_chars = 0;        // bytes (UTF-16: code units) < 0x80
    uint64_t non_ascii_chars = 0;    // bytes >= 0x80 (UTF-16: code points >= 0x80)
    uint64_t utf8_continuation = 0;  // bytes 0x80..0xBF (UTF-8 continuation range)
    uint64_t invalid_sequences = 0;  // malformed UTF-8 / unpaired UTF-16 surrogates
    // Same 7 delimiters, same order, as ChunkStats::delimiters in
    // stats.hpp: , ; : = \t | space.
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

// State carried between consecutive scan() calls over ONE stream. This is
// what lets the I/O layer read a file in small, cache-resident blocks
// (see io.hpp / analyzer.cpp) instead of needing the whole file mapped:
// a line, a "\r\n" pair or a multi-byte UTF-8 sequence may straddle a
// block boundary and is still accounted for exactly once.
struct ScanState {
    uint64_t open_line_bytes = 0;  // bytes of the current, not yet terminated line
    unsigned char prev_byte = 0;   // last byte of the previous piece (CRLF across pieces)
    // UTF-8 validator: continuation bytes still expected, and the allowed
    // range for the NEXT one (narrower than 0x80..0xBF right after E0, ED,
    // F0 and F4, which is how overlongs and surrogates are rejected).
    uint8_t utf8_need = 0;
    uint8_t utf8_lo = 0x80;
    uint8_t utf8_hi = 0xBF;
};

namespace detail {

// One step of a strict UTF-8 validator (RFC 3629 / Unicode table 3-7).
// Counts each maximal invalid subpart as one invalid sequence.
inline void utf8_step(ScanState& st, ScanResult& r, unsigned char c) noexcept {
    if (st.utf8_need) {
        if (c >= st.utf8_lo && c <= st.utf8_hi) {
            --st.utf8_need;
            st.utf8_lo = 0x80;
            st.utf8_hi = 0xBF;
            return;
        }
        // Truncated sequence: count it, then re-examine c as a fresh start.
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
    r.invalid_sequences++; // 0x80..0xC1 as a lead byte, or 0xF5..0xFF
}

// Validates one SIMD block p[0..width) given its non-ASCII bitmask
// (bit i set <=> p[i] >= 0x80). Only the non-ASCII bytes are visited: an
// ASCII byte can only matter by interrupting a pending sequence, which
// shows up as a gap between the expected and actual position of the next
// non-ASCII byte (or the block ending early). Exactly equivalent to
// running utf8_step over every byte, but for text that is mostly ASCII
// with some umlauts/accents it touches a few bytes per block instead of
// all of them. Called only for blocks with a non-ASCII byte or a pending
// sequence, so pure-ASCII input never pays for it.
inline void utf8_block_masked(ScanState& st, ScanResult& r, const unsigned char* p, uint64_t hi_mask,
                              unsigned width) noexcept {
    unsigned expect = 0; // where a pending sequence's next byte must be
    while (hi_mask) {
        const unsigned pos = static_cast<unsigned>(__builtin_ctzll(hi_mask));
        if (st.utf8_need && pos != expect) { // an ASCII byte cut the sequence short
            r.invalid_sequences++;
            st.utf8_need = 0;
            st.utf8_lo = 0x80;
            st.utf8_hi = 0xBF;
        }
        utf8_step(st, r, p[pos]);
        expect = pos + 1;
        hi_mask &= hi_mask - 1;
    }
    if (st.utf8_need && expect != width) { // ASCII byte after the last non-ASCII one
        r.invalid_sequences++;
        st.utf8_need = 0;
        st.utf8_lo = 0x80;
        st.utf8_hi = 0xBF;
    }
}

// Closes one line ending at the '\n' at data[pos]. `line_start` may be
// negative: it is relative to `data`, and a line continued from the
// previous piece starts before it (see ScanState::open_line_bytes).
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

// Scalar processing of data[from..len) -- the reference semantics, used
// both as the scalar kernel and as the SIMD kernels' tail loop.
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

// Common bookkeeping at the end of every scan() call. `non_ascii_before`
// is r.non_ascii_chars as it was when this piece started: every byte of
// the piece that wasn't counted as non-ASCII is ASCII ('\n'/'\r' included).
inline void end_piece(const char* data, size_t len, ScanResult& r, ScanState& st, int64_t line_start,
                      uint64_t non_ascii_before) noexcept {
    r.ascii_chars += len - (r.non_ascii_chars - non_ascii_before);
    st.open_line_bytes = static_cast<uint64_t>(static_cast<int64_t>(len) - line_start);
    if (len) st.prev_byte = static_cast<unsigned char>(data[len - 1]);
}

} // namespace detail

// Folds the stream's possible unterminated final line into `r` and flags
// a UTF-8 sequence cut off by end of stream. Call exactly once per stream.
// A final line ending in a lone '\r' ("abc\r" at EOF) has the '\r'
// excluded from its length, like a CRLF-terminated line.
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
