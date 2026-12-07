#pragma once

#include "arch.hpp"
#include "types.hpp"

#if FASTLOG_X86
#include <immintrin.h>

namespace fastlog::kernel::avx2 {

namespace detail {

#define FASTLOG_AVX2 __attribute__((target("avx2,popcnt,bmi")))
#define FASTLOG_AVX2_INLINE __attribute__((target("avx2,popcnt,bmi"), always_inline))

// Needs its own target("avx2") function because lambdas don't inherit the
// target attribute from their enclosing function.
FASTLOG_AVX2
inline uint64_t hsum_avx2(__m256i v) noexcept {
    __m256i sad = _mm256_sad_epu8(v, _mm256_setzero_si256());
    return static_cast<uint64_t>(_mm256_extract_epi64(sad, 0)) +
           static_cast<uint64_t>(_mm256_extract_epi64(sad, 1)) +
           static_cast<uint64_t>(_mm256_extract_epi64(sad, 2)) +
           static_cast<uint64_t>(_mm256_extract_epi64(sad, 3));
}

// Flushes the uint8-lane accumulators into `r` and resets them. This MUST
// be a real target("avx2") function, not a lambda inside scan(): a lambda
// does not inherit its enclosing function's target attribute, so it would
// be compiled for the baseline (non-AVX2) target while handling __m256i.
// On Windows x64, passing __m256i by value then goes through a stack
// temporary that non-AVX2 code doesn't reliably 32-byte align -- a real,
// reproducible SIGSEGV this project shipped once (caught by
// tests/cli_regression.cpp, not by the in-process unit tests, where the
// compiler inlined the problem away). Accumulators are passed by
// reference; the only by-value __m256i crossings are into AVX2-targeted
// functions.
FASTLOG_AVX2
inline void flush_accumulators(ScanResult& r,
                                __m256i& acc_comma, __m256i& acc_semi, __m256i& acc_colon, __m256i& acc_eq,
                                __m256i& acc_tab, __m256i& acc_pipe, __m256i& acc_space) noexcept {
    r.delimiters[0] += hsum_avx2(acc_comma);
    r.delimiters[1] += hsum_avx2(acc_semi);
    r.delimiters[2] += hsum_avx2(acc_colon);
    r.delimiters[3] += hsum_avx2(acc_eq);
    r.delimiters[4] += hsum_avx2(acc_tab);
    r.delimiters[5] += hsum_avx2(acc_pipe);
    r.delimiters[6] += hsum_avx2(acc_space);

    const __m256i vzero = _mm256_setzero_si256();
    acc_comma = acc_semi = acc_colon = acc_eq = vzero;
    acc_tab = acc_pipe = acc_space = vzero;
}

// ---------------------------------------------------------------------------
// SIMD UTF-8 validation (Keiser & Lemire, "Validating UTF-8 In Less Than
// One Instruction Per Byte", 2021 -- the algorithm simdjson uses). Each
// byte is classified by three 16-entry nibble lookups (high nibble of the
// previous byte, low nibble of the previous byte, high nibble of the
// current byte); ANDing them leaves an error bit exactly where a 2-byte
// rule is broken (too short, too long, overlong, surrogate, > U+10FFFF).
// Third/fourth-byte continuation requirements are checked separately with
// two saturating subtractions. Only a yes/no per block: blocks that fail
// are re-run through the exact scalar validator so invalid sequences are
// counted precisely (see scan()).
// ---------------------------------------------------------------------------

constexpr uint8_t TOO_SHORT = 1 << 0;
constexpr uint8_t TOO_LONG = 1 << 1;
constexpr uint8_t OVERLONG_3 = 1 << 2;
constexpr uint8_t TOO_LARGE = 1 << 3;
constexpr uint8_t SURROGATE = 1 << 4;
constexpr uint8_t OVERLONG_2 = 1 << 5;
constexpr uint8_t TOO_LARGE_1000 = 1 << 6;
constexpr uint8_t OVERLONG_4 = 1 << 6;
constexpr uint8_t TWO_CONTS = 1 << 7;
constexpr uint8_t CARRY = TOO_SHORT | TOO_LONG | TWO_CONTS;

#define FASTLOG_REP16(...) __VA_ARGS__, __VA_ARGS__

FASTLOG_AVX2_INLINE
inline __m256i utf8_errors(const __m256i input, const __m256i prev_input) noexcept {
    const __m256i byte_1_high_tbl = _mm256_setr_epi8(FASTLOG_REP16(
        TOO_LONG, TOO_LONG, TOO_LONG, TOO_LONG, TOO_LONG, TOO_LONG, TOO_LONG, TOO_LONG,
        TWO_CONTS, TWO_CONTS, TWO_CONTS, TWO_CONTS,
        TOO_SHORT | OVERLONG_2,
        TOO_SHORT,
        TOO_SHORT | OVERLONG_3 | SURROGATE,
        static_cast<char>(TOO_SHORT | TOO_LARGE | TOO_LARGE_1000 | OVERLONG_4)));
    const __m256i byte_1_low_tbl = _mm256_setr_epi8(FASTLOG_REP16(
        static_cast<char>(CARRY | OVERLONG_3 | OVERLONG_2 | OVERLONG_4),
        static_cast<char>(CARRY | OVERLONG_2),
        static_cast<char>(CARRY), static_cast<char>(CARRY),
        static_cast<char>(CARRY | TOO_LARGE),
        static_cast<char>(CARRY | TOO_LARGE | TOO_LARGE_1000),
        static_cast<char>(CARRY | TOO_LARGE | TOO_LARGE_1000),
        static_cast<char>(CARRY | TOO_LARGE | TOO_LARGE_1000),
        static_cast<char>(CARRY | TOO_LARGE | TOO_LARGE_1000),
        static_cast<char>(CARRY | TOO_LARGE | TOO_LARGE_1000),
        static_cast<char>(CARRY | TOO_LARGE | TOO_LARGE_1000),
        static_cast<char>(CARRY | TOO_LARGE | TOO_LARGE_1000),
        static_cast<char>(CARRY | TOO_LARGE | TOO_LARGE_1000),
        static_cast<char>(CARRY | TOO_LARGE | TOO_LARGE_1000 | SURROGATE),
        static_cast<char>(CARRY | TOO_LARGE | TOO_LARGE_1000),
        static_cast<char>(CARRY | TOO_LARGE | TOO_LARGE_1000)));
    const __m256i byte_2_high_tbl = _mm256_setr_epi8(FASTLOG_REP16(
        TOO_SHORT, TOO_SHORT, TOO_SHORT, TOO_SHORT, TOO_SHORT, TOO_SHORT, TOO_SHORT, TOO_SHORT,
        static_cast<char>(TOO_LONG | OVERLONG_2 | TWO_CONTS | OVERLONG_3 | TOO_LARGE_1000 | OVERLONG_4),
        static_cast<char>(TOO_LONG | OVERLONG_2 | TWO_CONTS | OVERLONG_3 | TOO_LARGE),
        static_cast<char>(TOO_LONG | OVERLONG_2 | TWO_CONTS | SURROGATE | TOO_LARGE),
        static_cast<char>(TOO_LONG | OVERLONG_2 | TWO_CONTS | SURROGATE | TOO_LARGE),
        TOO_SHORT, TOO_SHORT, TOO_SHORT, TOO_SHORT));

    // prev<N>: the input shifted right by N bytes, with the last N bytes of
    // prev_input shifted in at the front.
    const __m256i joined = _mm256_permute2x128_si256(prev_input, input, 0x21);
    const __m256i prev1 = _mm256_alignr_epi8(input, joined, 16 - 1);
    const __m256i prev2 = _mm256_alignr_epi8(input, joined, 16 - 2);
    const __m256i prev3 = _mm256_alignr_epi8(input, joined, 16 - 3);

    const __m256i nib = _mm256_set1_epi8(0x0F);
    const __m256i b1h = _mm256_shuffle_epi8(byte_1_high_tbl, _mm256_and_si256(_mm256_srli_epi16(prev1, 4), nib));
    const __m256i b1l = _mm256_shuffle_epi8(byte_1_low_tbl, _mm256_and_si256(prev1, nib));
    const __m256i b2h = _mm256_shuffle_epi8(byte_2_high_tbl, _mm256_and_si256(_mm256_srli_epi16(input, 4), nib));
    const __m256i special = _mm256_and_si256(_mm256_and_si256(b1h, b1l), b2h);

    const __m256i is_third = _mm256_subs_epu8(prev2, _mm256_set1_epi8(static_cast<char>(0xE0 - 0x80)));
    const __m256i is_fourth = _mm256_subs_epu8(prev3, _mm256_set1_epi8(static_cast<char>(0xF0 - 0x80)));
    const __m256i must23_80 = _mm256_and_si256(_mm256_or_si256(is_third, is_fourth), _mm256_set1_epi8(static_cast<char>(0x80)));
    return _mm256_xor_si256(must23_80, special);
}

// Non-zero iff the vector ends inside a multi-byte sequence (a lead byte
// in one of its last 3 positions that needs more bytes than remain).
FASTLOG_AVX2_INLINE
inline bool ends_incomplete(const __m256i input) noexcept {
    const __m256i max_value = _mm256_setr_epi8(
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        static_cast<char>(0xF0 - 1), static_cast<char>(0xE0 - 1), static_cast<char>(0xC0 - 1));
    return !_mm256_testz_si256(_mm256_subs_epu8(input, max_value), _mm256_subs_epu8(input, max_value));
}

} // namespace detail

// Fused single-pass AVX2 kernel, 64 bytes (two 32-byte vectors) per
// iteration:
//   - delimiters: counted in uint8 vector lanes, flushed every 127 iterations
//   - line statistics: from a 64-bit newline bitmask, one ctz per '\n'
//   - non-ASCII: only for blocks whose sign-bit mask is non-zero, so pure
//     ASCII input (the common case for logs) never pays for it; such
//     blocks are popcounted and validated with the SIMD UTF-8 check, and
//     only blocks that FAIL it go through the exact scalar validator.
// Hot counters live in locals (not in `r`/`st`, which the compiler must
// assume may alias each other and keep reloading from memory).
//
// Streaming: may be called any number of times with consecutive pieces of
// one stream and the same `st`; call kernel::finish() after the last one.
FASTLOG_AVX2
inline void scan(const char* data, size_t len, ScanResult& r, ScanState& st) noexcept {
    const unsigned char prev_piece_byte = st.prev_byte;
    int64_t line_start = -static_cast<int64_t>(st.open_line_bytes);
    uint64_t lines = 0, empty = 0, sum = 0, max_len = 0, crlf = 0, lf = 0;
    uint64_t non_ascii = 0, cont = 0;
    // UTF-8 validator state + invalid count, kept apart from the hot
    // counters: it is only touched by the (rare) non-ASCII paths.
    ScanState u8 = st;
    ScanResult u8r;

    const __m256i vnewline = _mm256_set1_epi8('\n');
    const __m256i vcomma   = _mm256_set1_epi8(',');
    const __m256i vsemi    = _mm256_set1_epi8(';');
    const __m256i vcolon   = _mm256_set1_epi8(':');
    const __m256i vequals  = _mm256_set1_epi8('=');
    const __m256i vtab     = _mm256_set1_epi8('\t');
    const __m256i vpipe    = _mm256_set1_epi8('|');
    const __m256i vspace   = _mm256_set1_epi8(' ');
    const __m256i vcont    = _mm256_set1_epi8(static_cast<char>(0xC0)); // signed < -64 <=> 0x80..0xBF
    const __m256i vzero    = _mm256_setzero_si256();

    __m256i acc_comma = vzero, acc_semi = vzero, acc_colon = vzero, acc_eq = vzero;
    __m256i acc_tab = vzero, acc_pipe = vzero, acc_space = vzero;
    int batch = 0;

    size_t i = 0;
    for (; i + 64 <= len; i += 64) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i + 32));

        // Each lane gains at most 2 per iteration, so the uint8
        // accumulators are flushed every 127 iterations (254 <= 255).
        acc_comma = _mm256_sub_epi8(_mm256_sub_epi8(acc_comma, _mm256_cmpeq_epi8(a, vcomma)), _mm256_cmpeq_epi8(b, vcomma));
        acc_semi  = _mm256_sub_epi8(_mm256_sub_epi8(acc_semi,  _mm256_cmpeq_epi8(a, vsemi)),  _mm256_cmpeq_epi8(b, vsemi));
        acc_colon = _mm256_sub_epi8(_mm256_sub_epi8(acc_colon, _mm256_cmpeq_epi8(a, vcolon)), _mm256_cmpeq_epi8(b, vcolon));
        acc_eq    = _mm256_sub_epi8(_mm256_sub_epi8(acc_eq,    _mm256_cmpeq_epi8(a, vequals)), _mm256_cmpeq_epi8(b, vequals));
        acc_tab   = _mm256_sub_epi8(_mm256_sub_epi8(acc_tab,   _mm256_cmpeq_epi8(a, vtab)),   _mm256_cmpeq_epi8(b, vtab));
        acc_pipe  = _mm256_sub_epi8(_mm256_sub_epi8(acc_pipe,  _mm256_cmpeq_epi8(a, vpipe)),  _mm256_cmpeq_epi8(b, vpipe));
        acc_space = _mm256_sub_epi8(_mm256_sub_epi8(acc_space, _mm256_cmpeq_epi8(a, vspace)), _mm256_cmpeq_epi8(b, vspace));

        // Sign bits = "byte >= 0x80" (unsigned by construction).
        const uint64_t hi_mask = static_cast<uint32_t>(_mm256_movemask_epi8(a)) |
                                 (static_cast<uint64_t>(static_cast<uint32_t>(_mm256_movemask_epi8(b))) << 32);
        if (__builtin_expect((hi_mask | u8.utf8_need) != 0, 0)) {
            const uint64_t cont_mask =
                static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpgt_epi8(vcont, a))) |
                (static_cast<uint64_t>(static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpgt_epi8(vcont, b)))) << 32);
            non_ascii += static_cast<uint64_t>(__builtin_popcountll(hi_mask));
            cont += static_cast<uint64_t>(__builtin_popcountll(cont_mask));

            // SIMD check needs the bytes before the block only if a
            // sequence is pending; with none pending, an all-ASCII "previous
            // block" is equivalent. A sequence pending from the previous
            // PIECE has no bytes in memory here -> exact scalar path.
            bool fast = false;
            if (u8.utf8_need == 0 || i >= 32) {
                const __m256i prev = u8.utf8_need
                    ? _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i - 32))
                    : vzero;
                const __m256i err = _mm256_or_si256(detail::utf8_errors(a, prev), detail::utf8_errors(b, a));
                fast = _mm256_testz_si256(err, err) != 0;
            }
            if (fast) {
                // Block valid. Its end may sit inside a (so far valid)
                // sequence: rebuild the exact scalar state from the last
                // lead byte (within the last 3 bytes).
                u8.utf8_need = 0;
                u8.utf8_lo = 0x80;
                u8.utf8_hi = 0xBF;
                if (detail::ends_incomplete(b)) {
                    size_t lead = 63;
                    while (static_cast<unsigned char>(data[i + lead]) < 0xC0) --lead;
                    for (size_t k = lead; k < 64; ++k) {
                        kernel::detail::utf8_step(u8, u8r, static_cast<unsigned char>(data[i + k]));
                    }
                }
            } else {
                kernel::detail::utf8_block_masked(u8, u8r, reinterpret_cast<const unsigned char*>(data + i),
                                                  hi_mask, 64);
            }
        }

        uint64_t nl_mask = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, vnewline))) |
                           (static_cast<uint64_t>(static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(b, vnewline)))) << 32);
        while (nl_mask) {
            const size_t pos = i + static_cast<size_t>(__builtin_ctzll(nl_mask));
            uint64_t l = static_cast<uint64_t>(static_cast<int64_t>(pos) - line_start);
            const unsigned char before = pos ? static_cast<unsigned char>(data[pos - 1]) : prev_piece_byte;
            if (l > 0 && before == '\r') { crlf++; l--; } else { lf++; }
            sum += l;
            max_len = l > max_len ? l : max_len;
            empty += (l == 0);
            lines++;
            line_start = static_cast<int64_t>(pos) + 1;
            nl_mask &= nl_mask - 1;
        }

        if (++batch >= 127) {
            detail::flush_accumulators(r, acc_comma, acc_semi, acc_colon, acc_eq, acc_tab, acc_pipe, acc_space);
            batch = 0;
        }
    }
    if (batch > 0) {
        detail::flush_accumulators(r, acc_comma, acc_semi, acc_colon, acc_eq, acc_tab, acc_pipe, acc_space);
    }

    // Publish the vector-loop counters, then let the scalar reference code
    // handle the < 64-byte tail with the exact same semantics.
    r.lines += lines;
    r.empty_lines += empty;
    r.line_length_sum += sum;
    if (max_len > r.max_line_length) r.max_line_length = max_len;
    r.crlf_count += crlf;
    r.lf_count += lf;
    const uint64_t non_ascii_before = r.non_ascii_chars;
    r.non_ascii_chars += non_ascii;
    r.utf8_continuation += cont;
    r.invalid_sequences += u8r.invalid_sequences;
    st.utf8_need = u8.utf8_need;
    st.utf8_lo = u8.utf8_lo;
    st.utf8_hi = u8.utf8_hi;

    kernel::detail::scan_bytes(data, i, len, r, st, line_start, prev_piece_byte);
    kernel::detail::end_piece(data, len, r, st, line_start, non_ascii_before);
}

#undef FASTLOG_REP16
#undef FASTLOG_AVX2
#undef FASTLOG_AVX2_INLINE

} // namespace fastlog::kernel::avx2

#endif // FASTLOG_X86
