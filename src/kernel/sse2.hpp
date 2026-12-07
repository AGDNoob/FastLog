#pragma once

#include "arch.hpp"
#include "types.hpp"

#if FASTLOG_X86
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
// for why.
__attribute__((target("sse2")))
inline void flush_accumulators(ScanResult& r,
                                __m128i& acc_comma, __m128i& acc_semi, __m128i& acc_colon, __m128i& acc_eq,
                                __m128i& acc_tab, __m128i& acc_pipe, __m128i& acc_space) noexcept {
    r.delimiters[0] += hsum_sse2(acc_comma);
    r.delimiters[1] += hsum_sse2(acc_semi);
    r.delimiters[2] += hsum_sse2(acc_colon);
    r.delimiters[3] += hsum_sse2(acc_eq);
    r.delimiters[4] += hsum_sse2(acc_tab);
    r.delimiters[5] += hsum_sse2(acc_pipe);
    r.delimiters[6] += hsum_sse2(acc_space);

    const __m128i vzero = _mm_setzero_si128();
    acc_comma = acc_semi = acc_colon = acc_eq = vzero;
    acc_tab = acc_pipe = acc_space = vzero;
}

} // namespace detail

// Fused single-pass SSE2 kernel -- fallback for CPUs without AVX2 (every
// x86-64 CPU has SSE2). Same design as avx2::scan, 16 bytes per block.
// No POPCNT here (not guaranteed on SSE2-only CPUs); the per-block counts
// of non-ASCII/continuation bytes are at most 16, so a simple
// clear-lowest-bit loop is fine and only runs for non-ASCII blocks.
//
// Streaming: may be called any number of times with consecutive pieces of
// one stream and the same `st`; call kernel::finish() after the last one.
__attribute__((target("sse2")))
inline void scan(const char* data, size_t len, ScanResult& r, ScanState& st) noexcept {
    const uint64_t non_ascii_before = r.non_ascii_chars;
    const unsigned char prev_piece_byte = st.prev_byte;
    int64_t line_start = -static_cast<int64_t>(st.open_line_bytes);

    const __m128i vnewline = _mm_set1_epi8('\n');
    const __m128i vcomma   = _mm_set1_epi8(',');
    const __m128i vsemi    = _mm_set1_epi8(';');
    const __m128i vcolon   = _mm_set1_epi8(':');
    const __m128i vequals  = _mm_set1_epi8('=');
    const __m128i vtab     = _mm_set1_epi8('\t');
    const __m128i vpipe    = _mm_set1_epi8('|');
    const __m128i vspace   = _mm_set1_epi8(' ');
    const __m128i vcont    = _mm_set1_epi8(static_cast<char>(0xC0));
    const __m128i vzero    = _mm_setzero_si128();

    __m128i acc_comma = vzero, acc_semi = vzero, acc_colon = vzero, acc_eq = vzero;
    __m128i acc_tab = vzero, acc_pipe = vzero, acc_space = vzero;
    int batch = 0;

    size_t i = 0;
    for (; i + 16 <= len; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));

        acc_comma = _mm_sub_epi8(acc_comma, _mm_cmpeq_epi8(v, vcomma));
        acc_semi  = _mm_sub_epi8(acc_semi,  _mm_cmpeq_epi8(v, vsemi));
        acc_colon = _mm_sub_epi8(acc_colon, _mm_cmpeq_epi8(v, vcolon));
        acc_eq    = _mm_sub_epi8(acc_eq,    _mm_cmpeq_epi8(v, vequals));
        acc_tab   = _mm_sub_epi8(acc_tab,   _mm_cmpeq_epi8(v, vtab));
        acc_pipe  = _mm_sub_epi8(acc_pipe,  _mm_cmpeq_epi8(v, vpipe));
        acc_space = _mm_sub_epi8(acc_space, _mm_cmpeq_epi8(v, vspace));

        uint32_t hi_mask = static_cast<uint32_t>(_mm_movemask_epi8(v));
        if (hi_mask | st.utf8_need) {
            if (hi_mask) {
                uint32_t cont_mask = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpgt_epi8(vcont, v)));
                for (uint32_t m = hi_mask; m; m &= m - 1) r.non_ascii_chars++;
                for (uint32_t m = cont_mask; m; m &= m - 1) r.utf8_continuation++;
            }
            kernel::detail::utf8_block_masked(st, r, reinterpret_cast<const unsigned char*>(data + i), hi_mask, 16);
        }

        uint32_t nl_mask = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vnewline)));
        while (nl_mask) {
            kernel::detail::close_line(r, data, i + static_cast<unsigned>(__builtin_ctz(nl_mask)), line_start,
                                       prev_piece_byte);
            nl_mask &= nl_mask - 1;
        }

        if (++batch >= 255) {
            detail::flush_accumulators(r, acc_comma, acc_semi, acc_colon, acc_eq, acc_tab, acc_pipe, acc_space);
            batch = 0;
        }
    }
    if (batch > 0) {
        detail::flush_accumulators(r, acc_comma, acc_semi, acc_colon, acc_eq, acc_tab, acc_pipe, acc_space);
    }

    kernel::detail::scan_bytes(data, i, len, r, st, line_start, prev_piece_byte);
    kernel::detail::end_piece(data, len, r, st, line_start, non_ascii_before);
}

} // namespace fastlog::kernel::sse2

#endif // FASTLOG_X86
