#pragma once

#include "types.hpp"
#include <immintrin.h>

namespace fastlog::kernel::avx2 {

namespace detail {

// Needs its own __attribute__((target("avx2"))) function because lambdas
// don't inherit the target attribute from their enclosing function (same
// reason the pre-rewrite simd.hpp pulled hsum_avx2 out of count_chars_*).
__attribute__((target("avx2")))
inline uint64_t hsum_avx2(__m256i v) noexcept {
    __m256i sad = _mm256_sad_epu8(v, _mm256_setzero_si256());
    return static_cast<uint64_t>(_mm256_extract_epi64(sad, 0)) +
           static_cast<uint64_t>(_mm256_extract_epi64(sad, 1)) +
           static_cast<uint64_t>(_mm256_extract_epi64(sad, 2)) +
           static_cast<uint64_t>(_mm256_extract_epi64(sad, 3));
}

// Flushes the 8 uint8-lane accumulators into `r`'s 64-bit totals and
// resets them to zero. This MUST be a real __attribute__((target("avx2")))
// function, not a lambda defined inside scan_range: a lambda does not
// inherit its enclosing function's target attribute (same reason
// hsum_avx2 above is pulled out), so it is compiled against the
// translation unit's baseline (non-AVX2) target despite manipulating
// __m256i values. On Windows x64, passing/returning __m256i crosses the
// ABI as a pointer to a caller-allocated, 32-byte-aligned temporary; code
// compiled without AVX2 enabled does not reliably guarantee that
// alignment for its own stack temporaries, which manifested as a real,
// reproducible SIGSEGV inside hsum_avx2 (a vmovdqa spilling the
// by-value parameter to an unaligned stack slot) as soon as this path ran
// through a non-inlined call from such a lambda -- caught by running the
// real binary against a multi-megabyte file, not by the unit tests, which
// called avx2::scan_range directly in a context small enough for the
// compiler to inline the whole thing and never hit the ABI boundary. Every
// accumulator is passed by reference: references are plain addresses, so
// no by-value __m256i ever crosses a function boundary except inside this
// properly-attributed function and hsum_avx2 above, both compiled
// consistently with AVX2 enabled.
__attribute__((target("avx2")))
inline void flush_accumulators(ScanResult& r,
                                __m256i& acc_comma, __m256i& acc_semi, __m256i& acc_colon, __m256i& acc_eq,
                                __m256i& acc_tab, __m256i& acc_pipe, __m256i& acc_space,
                                __m256i& acc_nonascii) noexcept {
    r.delimiters[0] += hsum_avx2(acc_comma);
    r.delimiters[1] += hsum_avx2(acc_semi);
    r.delimiters[2] += hsum_avx2(acc_colon);
    r.delimiters[3] += hsum_avx2(acc_eq);
    r.delimiters[4] += hsum_avx2(acc_tab);
    r.delimiters[5] += hsum_avx2(acc_pipe);
    r.delimiters[6] += hsum_avx2(acc_space);
    r.non_ascii_chars += hsum_avx2(acc_nonascii);

    const __m256i vzero = _mm256_setzero_si256();
    acc_comma = acc_semi = acc_colon = acc_eq = vzero;
    acc_tab = acc_pipe = acc_space = acc_nonascii = vzero;
}

} // namespace detail

// Fused single-pass AVX2 kernel. Unlike the pre-rewrite
// simd.hpp, this makes exactly one pass over `data`: delimiter/non-ASCII
// counting AND line statistics (length, max, empty count, CRLF) are all
// derived from the same 32-byte load. Line statistics are computed
// incrementally from each block's newline bitmask -- the position of
// every '\n' in the block is extracted with ctz -- so no newline-position
// array is ever materialized; the only state carried across blocks is
// `line_start`, the offset of the line currently being accumulated.
__attribute__((target("avx2")))
inline ScanResult scan_range(const char* data, size_t len) noexcept {
    ScanResult r;

    const __m256i vnewline = _mm256_set1_epi8('\n');
    const __m256i vcomma   = _mm256_set1_epi8(',');
    const __m256i vsemi    = _mm256_set1_epi8(';');
    const __m256i vcolon   = _mm256_set1_epi8(':');
    const __m256i vequals  = _mm256_set1_epi8('=');
    const __m256i vtab     = _mm256_set1_epi8('\t');
    const __m256i vpipe    = _mm256_set1_epi8('|');
    const __m256i vspace   = _mm256_set1_epi8(' ');
    const __m256i vzero    = _mm256_setzero_si256();

    __m256i acc_comma = vzero, acc_semi = vzero, acc_colon = vzero, acc_eq = vzero;
    __m256i acc_tab = vzero, acc_pipe = vzero, acc_space = vzero, acc_nonascii = vzero;
    int batch = 0;

    // uint8 lanes in the accumulators above saturate-free-wrap at 256, so
    // they must be flushed into the 64-bit totals before 255 iterations
    // (255, not 256, leaves headroom -- see the original simd.hpp comment
    // this is carried over from). Flushing is a real function, not a
    // lambda -- see detail::flush_accumulators's doc comment for why that
    // distinction is safety-critical here, not just a style preference.

    size_t i = 0;
    size_t line_start = 0; // offset (relative to `data`) of the current open line

    for (; i + 32 <= len; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));

        acc_comma = _mm256_sub_epi8(acc_comma, _mm256_cmpeq_epi8(v, vcomma));
        acc_semi  = _mm256_sub_epi8(acc_semi,  _mm256_cmpeq_epi8(v, vsemi));
        acc_colon = _mm256_sub_epi8(acc_colon, _mm256_cmpeq_epi8(v, vcolon));
        acc_eq    = _mm256_sub_epi8(acc_eq,    _mm256_cmpeq_epi8(v, vequals));
        acc_tab   = _mm256_sub_epi8(acc_tab,   _mm256_cmpeq_epi8(v, vtab));
        acc_pipe  = _mm256_sub_epi8(acc_pipe,  _mm256_cmpeq_epi8(v, vpipe));
        acc_space = _mm256_sub_epi8(acc_space, _mm256_cmpeq_epi8(v, vspace));
        // Signed cmpgt(0, v) is true
        // exactly when v's sign bit is set, i.e. the byte's unsigned value
        // is >= 0x80 -- unlike the historical cmpgt(v, 127), which could
        // never be true for any int8 value.
        acc_nonascii = _mm256_sub_epi8(acc_nonascii, _mm256_cmpgt_epi8(vzero, v));

        uint32_t nl_mask = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vnewline)));
        while (nl_mask) {
            size_t pos = i + static_cast<unsigned>(__builtin_ctz(nl_mask));
            size_t line_len = pos - line_start;
            if (line_len > 0 && data[pos - 1] == '\r') {
                r.crlf_count++;
                line_len--;
            } else {
                r.lf_count++;
            }
            r.line_length_sum += line_len;
            if (line_len > r.max_line_length) r.max_line_length = line_len;
            if (line_len == 0) r.empty_lines++;
            r.lines++;
            line_start = pos + 1;
            nl_mask &= nl_mask - 1;
        }

        if (++batch >= 255) {
            detail::flush_accumulators(r, acc_comma, acc_semi, acc_colon, acc_eq, acc_tab, acc_pipe, acc_space,
                                        acc_nonascii);
            batch = 0;
        }
    }
    if (batch > 0) {
        detail::flush_accumulators(r, acc_comma, acc_semi, acc_colon, acc_eq, acc_tab, acc_pipe, acc_space,
                                    acc_nonascii);
    }

    // Scalar tail (< 32 bytes left) -- identical logic, byte at a time.
    for (; i < len; i++) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        switch (c) {
            case ',': r.delimiters[0]++; break;
            case ';': r.delimiters[1]++; break;
            case ':': r.delimiters[2]++; break;
            case '=': r.delimiters[3]++; break;
            case '\t': r.delimiters[4]++; break;
            case '|': r.delimiters[5]++; break;
            case ' ': r.delimiters[6]++; break;
            default: break;
        }
        if (c >= 0x80) r.non_ascii_chars++;
        if (c == '\n') {
            size_t line_len = i - line_start;
            if (line_len > 0 && data[i - 1] == '\r') {
                r.crlf_count++;
                line_len--;
            } else {
                r.lf_count++;
            }
            r.line_length_sum += line_len;
            if (line_len > r.max_line_length) r.max_line_length = line_len;
            if (line_len == 0) r.empty_lines++;
            r.lines++;
            line_start = i + 1;
        }
    }

    r.ascii_chars = len - r.non_ascii_chars; // newlines/CR are ASCII
    r.tail_len = len - line_start;
    return r;
}

} // namespace fastlog::kernel::avx2
