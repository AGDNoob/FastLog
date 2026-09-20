#pragma once

#include <cstdint>
#include <cstddef>
#include <immintrin.h>

#ifdef _WIN32
    #include <intrin.h>
#endif

namespace fastlog::simd {

struct CharCounts {
    uint64_t newlines = 0;
    uint64_t carriage_returns = 0;
    uint64_t commas = 0;
    uint64_t semicolons = 0;
    uint64_t colons = 0;
    uint64_t equals = 0;
    uint64_t tabs = 0;
    uint64_t pipes = 0;
    uint64_t spaces = 0;
    uint64_t non_ascii = 0;
};

#ifdef _WIN32
// Needs its own __attribute__((target("xsave"))) function because
// _xgetbv is only usable where the compiler knows XSAVE is enabled --
// calling it directly from a plain (non-targeted) function fails to
// compile ("target specific option mismatch"), same reason hsum_avx2 etc.
// below are pulled out of their callers instead of being inlined lambdas.
__attribute__((target("xsave")))
inline unsigned long long read_xcr0() noexcept {
    return _xgetbv(0);
}

// CPUID leaf 7 EBX bit 5 only says the *CPU* implements AVX2; it says
// nothing about whether the *OS* has enabled the extended register state
// AVX2 needs. Executing an AVX2 instruction when the OS hasn't done that
// raises #UD (illegal instruction), not a graceful fallback. The two
// prerequisites, per the Intel/AMD manuals, are:
//   1. CPUID.1:ECX.OSXSAVE[bit 27] -- the OS has exposed XSAVE/XGETBV.
//   2. XGETBV(XCR0) bits 1 (SSE) and 2 (AVX) both set -- the OS actually
//      opted in to saving/restoring the SSE+AVX register state (this is
//      what Windows/Linux both do when they enable AVX support; a very
//      old or minimal OS might expose OSXSAVE without setting this).
// The Linux path doesn't need this: __builtin_cpu_supports("avx2") goes
// through glibc's own CPU feature detection, which already accounts for
// OS support.
inline bool detect_avx2() noexcept {
    int info[4];
    __cpuid(info, 0);
    if (info[0] < 1) return false;

    __cpuid(info, 1);
    bool osxsave = (info[2] & (1 << 27)) != 0;
    bool has_avx = (info[2] & (1 << 28)) != 0;
    if (!osxsave || !has_avx) return false;

    unsigned long long xcr0 = read_xcr0();
    if ((xcr0 & 0x6) != 0x6) return false; // XMM (bit1) + YMM (bit2) state saved

    __cpuid(info, 0);
    if (info[0] < 7) return false;
    __cpuidex(info, 7, 0);
    return (info[1] & (1 << 5)) != 0; // AVX2 = EBX bit 5
}
#else
inline bool detect_avx2() noexcept {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2");
}
#endif

// Checkt zur runtime ob die CPU (und OS) AVX2 kann. Cached in a
// function-local static: C++11 guarantees thread-safe one-time
// initialization of magic statics, so concurrent callers from multiple
// worker threads never race on the cached value (the previous
// `static int cached` was a plain read/write from many threads with no
// synchronization at all, formally a data race even though it happened to
// work in practice).
inline bool cpu_has_avx2() noexcept {
    static const bool result = detect_avx2();
    return result;
}

// ============================================================================
// Brauch eigene function weil lambdas das target attribute nicht erben... compiler halt
// ============================================================================

__attribute__((target("avx2")))
inline uint64_t hsum_avx2(__m256i v) noexcept {
    __m256i sad = _mm256_sad_epu8(v, _mm256_setzero_si256());
    return static_cast<uint64_t>(_mm256_extract_epi64(sad, 0)) + 
           static_cast<uint64_t>(_mm256_extract_epi64(sad, 1)) +
           static_cast<uint64_t>(_mm256_extract_epi64(sad, 2)) + 
           static_cast<uint64_t>(_mm256_extract_epi64(sad, 3));
}

// ============================================================================
// Die schnelle version - ballert 32 bytes auf einmal durch, aber nur wenn CPU das kann
// ============================================================================

__attribute__((target("avx2")))
inline CharCounts count_chars_avx2_impl(const char* data, size_t len) noexcept {
    CharCounts result = {};
    
    const __m256i vnewline = _mm256_set1_epi8('\n');
    const __m256i vcr = _mm256_set1_epi8('\r');
    const __m256i vcomma = _mm256_set1_epi8(',');
    const __m256i vsemi = _mm256_set1_epi8(';');
    const __m256i vcolon = _mm256_set1_epi8(':');
    const __m256i vequals = _mm256_set1_epi8('=');
    const __m256i vtab = _mm256_set1_epi8('\t');
    const __m256i vpipe = _mm256_set1_epi8('|');
    const __m256i vspace = _mm256_set1_epi8(' ');
    const __m256i vzero = _mm256_setzero_si256();

    size_t i = 0;
    
    __m256i acc_nl = _mm256_setzero_si256();
    __m256i acc_cr = _mm256_setzero_si256();
    __m256i acc_comma = _mm256_setzero_si256();
    __m256i acc_semi = _mm256_setzero_si256();
    __m256i acc_colon = _mm256_setzero_si256();
    __m256i acc_eq = _mm256_setzero_si256();
    __m256i acc_tab = _mm256_setzero_si256();
    __m256i acc_pipe = _mm256_setzero_si256();
    __m256i acc_space = _mm256_setzero_si256();
    __m256i acc_nonascii = _mm256_setzero_si256();
    
    int batch = 0;
    
    for (; i + 32 <= len; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        
        acc_nl = _mm256_sub_epi8(acc_nl, _mm256_cmpeq_epi8(v, vnewline));
        acc_cr = _mm256_sub_epi8(acc_cr, _mm256_cmpeq_epi8(v, vcr));
        acc_comma = _mm256_sub_epi8(acc_comma, _mm256_cmpeq_epi8(v, vcomma));
        acc_semi = _mm256_sub_epi8(acc_semi, _mm256_cmpeq_epi8(v, vsemi));
        acc_colon = _mm256_sub_epi8(acc_colon, _mm256_cmpeq_epi8(v, vcolon));
        acc_eq = _mm256_sub_epi8(acc_eq, _mm256_cmpeq_epi8(v, vequals));
        acc_tab = _mm256_sub_epi8(acc_tab, _mm256_cmpeq_epi8(v, vtab));
        acc_pipe = _mm256_sub_epi8(acc_pipe, _mm256_cmpeq_epi8(v, vpipe));
        acc_space = _mm256_sub_epi8(acc_space, _mm256_cmpeq_epi8(v, vspace));
        // _mm256_cmpgt_epi8 is a SIGNED comparison. The original
        // `cmpgt(v, 127)` asked "is v (interpreted as int8) greater than
        // the largest possible int8 value" -- never true for any byte, so
        // non-ASCII detection only ever fired in the scalar tail below.
        // Comparing `0 > v` (signed) is true exactly when v's sign bit is
        // set, i.e. the byte's unsigned value is >= 0x80, which is what
        // "non-ASCII" actually means here.
        acc_nonascii = _mm256_sub_epi8(acc_nonascii, _mm256_cmpgt_epi8(vzero, v));
        
        if (++batch >= 255) {
            result.newlines += hsum_avx2(acc_nl);
            result.carriage_returns += hsum_avx2(acc_cr);
            result.commas += hsum_avx2(acc_comma);
            result.semicolons += hsum_avx2(acc_semi);
            result.colons += hsum_avx2(acc_colon);
            result.equals += hsum_avx2(acc_eq);
            result.tabs += hsum_avx2(acc_tab);
            result.pipes += hsum_avx2(acc_pipe);
            result.spaces += hsum_avx2(acc_space);
            result.non_ascii += hsum_avx2(acc_nonascii);
            
            acc_nl = acc_cr = acc_comma = acc_semi = acc_colon = _mm256_setzero_si256();
            acc_eq = acc_tab = acc_pipe = acc_space = acc_nonascii = _mm256_setzero_si256();
            batch = 0;
        }
    }
    
    if (batch > 0) {
        result.newlines += hsum_avx2(acc_nl);
        result.carriage_returns += hsum_avx2(acc_cr);
        result.commas += hsum_avx2(acc_comma);
        result.semicolons += hsum_avx2(acc_semi);
        result.colons += hsum_avx2(acc_colon);
        result.equals += hsum_avx2(acc_eq);
        result.tabs += hsum_avx2(acc_tab);
        result.pipes += hsum_avx2(acc_pipe);
        result.spaces += hsum_avx2(acc_space);
        result.non_ascii += hsum_avx2(acc_nonascii);
    }
    
    for (; i < len; i++) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        switch (c) {
            case '\n': result.newlines++; break;
            case '\r': result.carriage_returns++; break;
            case ',': result.commas++; break;
            case ';': result.semicolons++; break;
            case ':': result.colons++; break;
            case '=': result.equals++; break;
            case '\t': result.tabs++; break;
            case '|': result.pipes++; break;
            case ' ': result.spaces++; break;
        }
        if (c > 127) result.non_ascii++;
    }
    
    return result;
}

__attribute__((target("avx2")))
inline size_t find_newlines_avx2_impl(const char* data, size_t len, size_t* positions, size_t max_pos) noexcept {
    size_t count = 0;
    const __m256i vnewline = _mm256_set1_epi8('\n');
    
    size_t i = 0;
    for (; i + 32 <= len && count < max_pos; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        uint32_t mask = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vnewline)));
        
        while (mask && count < max_pos) {
            int bit = __builtin_ctz(mask);
            positions[count++] = i + bit;
            mask &= mask - 1;
        }
    }
    
    for (; i < len && count < max_pos; i++) {
        if (data[i] == '\n') positions[count++] = i;
    }
    
    return count;
}

// ============================================================================
// Fallback für ältere CPUs - SSE2 hat quasi jeder x86-64, also safe
// ============================================================================

__attribute__((target("sse2")))
inline CharCounts count_chars_sse2_impl(const char* data, size_t len) noexcept {
    CharCounts result = {};
    
    const __m128i vnewline = _mm_set1_epi8('\n');
    const __m128i vcr = _mm_set1_epi8('\r');
    const __m128i vcomma = _mm_set1_epi8(',');
    const __m128i vsemi = _mm_set1_epi8(';');
    const __m128i vcolon = _mm_set1_epi8(':');
    const __m128i vequals = _mm_set1_epi8('=');
    const __m128i vtab = _mm_set1_epi8('\t');
    const __m128i vpipe = _mm_set1_epi8('|');
    const __m128i vspace = _mm_set1_epi8(' ');
    const __m128i vzero = _mm_setzero_si128();

    size_t i = 0;

    for (; i + 64 <= len; i += 64) {
        for (int j = 0; j < 4; j++) {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i + j*16));

            result.newlines += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vnewline)));
            result.carriage_returns += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vcr)));
            result.commas += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vcomma)));
            result.semicolons += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vsemi)));
            result.colons += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vcolon)));
            result.equals += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vequals)));
            result.tabs += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vtab)));
            result.pipes += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vpipe)));
            result.spaces += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vspace)));
            // Same reasoning as the AVX2 impl above: signed
            // `cmpgt(v, 127)` is never true; `cmpgt(0, v)` correctly tests
            // the sign bit (byte >= 0x80).
            result.non_ascii += __builtin_popcount(_mm_movemask_epi8(_mm_cmpgt_epi8(vzero, v)));
        }
    }

    for (; i + 16 <= len; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));

        result.newlines += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vnewline)));
        result.carriage_returns += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vcr)));
        result.commas += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vcomma)));
        result.semicolons += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vsemi)));
        result.colons += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vcolon)));
        result.equals += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vequals)));
        result.tabs += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vtab)));
        result.pipes += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vpipe)));
        result.spaces += __builtin_popcount(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vspace)));
        result.non_ascii += __builtin_popcount(_mm_movemask_epi8(_mm_cmpgt_epi8(vzero, v)));
    }
    
    for (; i < len; i++) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        switch (c) {
            case '\n': result.newlines++; break;
            case '\r': result.carriage_returns++; break;
            case ',': result.commas++; break;
            case ';': result.semicolons++; break;
            case ':': result.colons++; break;
            case '=': result.equals++; break;
            case '\t': result.tabs++; break;
            case '|': result.pipes++; break;
            case ' ': result.spaces++; break;
        }
        if (c > 127) result.non_ascii++;
    }
    
    return result;
}

__attribute__((target("sse2")))
inline size_t find_newlines_sse2_impl(const char* data, size_t len, size_t* positions, size_t max_pos) noexcept {
    size_t count = 0;
    const __m128i vnewline = _mm_set1_epi8('\n');
    
    size_t i = 0;
    for (; i + 16 <= len && count < max_pos; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        int mask = _mm_movemask_epi8(_mm_cmpeq_epi8(v, vnewline));
        
        while (mask && count < max_pos) {
            int bit = __builtin_ctz(mask);
            positions[count++] = i + bit;
            mask &= mask - 1;
        }
    }
    
    for (; i < len && count < max_pos; i++) {
        if (data[i] == '\n') positions[count++] = i;
    }
    
    return count;
}

// ============================================================================
// Guckt welche SIMD version die CPU kann und ruft die richtige auf
// ============================================================================

inline CharCounts count_chars(const char* data, size_t len) noexcept {
    if (cpu_has_avx2()) {
        return count_chars_avx2_impl(data, len);
    }
    return count_chars_sse2_impl(data, len);
}

inline size_t find_newlines(const char* data, size_t len, size_t* positions, size_t max_pos) noexcept {
    if (cpu_has_avx2()) {
        return find_newlines_avx2_impl(data, len, positions, max_pos);
    }
    return find_newlines_sse2_impl(data, len, positions, max_pos);
}

} // namespace fastlog::simd
