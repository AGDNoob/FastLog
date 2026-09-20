#pragma once

#include "types.hpp"
#include <emmintrin.h>

namespace fastlog::kernel::sse2 {

namespace detail {

__attribute__((target("sse2")))
inline uint64_t hsum_sse2(__m128i v) noexcept {
    __m128i sad = _mm_sad_epu8(v, _mm_setzero_si128());
    return static_cast<uint64_t>(_mm_cvtsi128_si64(sad)) +
           static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(sad, 8)));
}

// Real function, not a lambda -- see avx2.hpp's detail::flush_accumulators
// for why. __m128i only needs 16-byte alignment, which the Windows x64
// ABI does guarantee unconditionally (unlike __m256i's 32-byte need), so
// this specific function was not observed to reproduce that bug -- it is
// restructured the same way anyway so nothing in this file relies on a
// lambda inheriting a target attribute it does not actually get.
__attribute__((target("sse2")))
inline void flush_accumulators(ScanResult& r,
                                __m128i& acc_comma, __m128i& acc_semi, __m128i& acc_colon, __m128i& acc_eq,
                                __m128i& acc_tab, __m128i& acc_pipe, __m128i& acc_space,
                                __m128i& acc_nonascii) noexcept {
    r.delimiters[0] += hsum_sse2(acc_comma);
    r.delimiters[1] += hsum_sse2(acc_semi);
    r.delimiters[2] += hsum_sse2(acc_colon);
    r.delimiters[3] += hsum_sse2(acc_eq);
    r.delimiters[4] += hsum_sse2(acc_tab);
    r.delimiters[5] += hsum_sse2(acc_pipe);
    r.delimiters[6] += hsum_sse2(acc_space);
    r.non_ascii_chars += hsum_sse2(acc_nonascii);

    const __m128i vzero = _mm_setzero_si128();
    acc_comma = acc_semi = acc_colon = acc_eq = vzero;
    acc_tab = acc_pipe = acc_space = acc_nonascii = vzero;
}

} // namespace detail

// Fused single-pass SSE2 kernel -- fallback for CPUs without AVX2 (every
// x86-64 CPU has SSE2). Same fused delimiter+line-stats design as
// avx2::scan_range, just 16 bytes per block instead of 32. The pre-rewrite
// simd.hpp's SSE2 path used movemask+popcount and added directly into the
// 64-bit counters every block; this instead reuses the AVX2 kernel's
// accumulate-then-periodically-flush strategy, which does less work per
// block (vector subtract instead of movemask+popcount for every one of
// the 7 delimiters need) and is a beneficial deviation from the original
// SSE2 code's style, not just a straight port -- verified against the
// same scalar oracle as everything else (see tests/test_fastlog.cpp).
__attribute__((target("sse2")))
inline ScanResult scan_range(const char* data, size_t len) noexcept {
    ScanResult r;

    const __m128i vnewline = _mm_set1_epi8('\n');
    const __m128i vcomma   = _mm_set1_epi8(',');
    const __m128i vsemi    = _mm_set1_epi8(';');
    const __m128i vcolon   = _mm_set1_epi8(':');
    const __m128i vequals  = _mm_set1_epi8('=');
    const __m128i vtab     = _mm_set1_epi8('\t');
    const __m128i vpipe    = _mm_set1_epi8('|');
    const __m128i vspace   = _mm_set1_epi8(' ');
    const __m128i vzero    = _mm_setzero_si128();

    __m128i acc_comma = vzero, acc_semi = vzero, acc_colon = vzero, acc_eq = vzero;
    __m128i acc_tab = vzero, acc_pipe = vzero, acc_space = vzero, acc_nonascii = vzero;
    int batch = 0;

    size_t i = 0;
    size_t line_start = 0;

    for (; i + 16 <= len; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));

        acc_comma = _mm_sub_epi8(acc_comma, _mm_cmpeq_epi8(v, vcomma));
        acc_semi  = _mm_sub_epi8(acc_semi,  _mm_cmpeq_epi8(v, vsemi));
        acc_colon = _mm_sub_epi8(acc_colon, _mm_cmpeq_epi8(v, vcolon));
        acc_eq    = _mm_sub_epi8(acc_eq,    _mm_cmpeq_epi8(v, vequals));
        acc_tab   = _mm_sub_epi8(acc_tab,   _mm_cmpeq_epi8(v, vtab));
        acc_pipe  = _mm_sub_epi8(acc_pipe,  _mm_cmpeq_epi8(v, vpipe));
        acc_space = _mm_sub_epi8(acc_space, _mm_cmpeq_epi8(v, vspace));
        acc_nonascii = _mm_sub_epi8(acc_nonascii, _mm_cmpgt_epi8(vzero, v));

        uint32_t nl_mask = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vnewline)));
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

    r.ascii_chars = len - r.non_ascii_chars;
    r.tail_len = len - line_start;
    return r;
}

} // namespace fastlog::kernel::sse2
