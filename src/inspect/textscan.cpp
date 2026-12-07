#include "textscan.hpp"
#include "../kernel/dispatch.hpp"

#include <cstdint>

namespace fastlog::inspect {

namespace {

size_t count_scalar(const char* p, size_t n) noexcept {
    size_t c = 0;
    for (size_t i = 0; i < n; ++i) c += p[i] == '\n';
    return c;
}

} // anonymous namespace

#if FASTLOG_X86
#include <immintrin.h>

namespace {

__attribute__((target("avx2,popcnt"))) size_t count_avx2(const char* p, size_t n) noexcept {
    const __m256i nl = _mm256_set1_epi8('\n');
    size_t c = 0, i = 0;
    for (; i + 64 <= n; i += 64) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 32));
        const uint32_t ma = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(a, nl)));
        const uint32_t mb = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(b, nl)));
        c += static_cast<size_t>(_mm_popcnt_u64((static_cast<uint64_t>(mb) << 32) | ma));
    }
    return c + count_scalar(p + i, n - i);
}

size_t count_sse2(const char* p, size_t n) noexcept {
    const __m128i nl = _mm_set1_epi8('\n');
    size_t c = 0, i = 0;
    for (; i + 16 <= n; i += 16) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        unsigned m = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(a, nl)));
        while (m) {
            m &= m - 1;
            ++c;
        }
    }
    return c + count_scalar(p + i, n - i);
}

} // anonymous namespace

size_t count_newlines(const char* p, size_t n) noexcept {
    static const bool avx2 = kernel::cpu_supports_avx2();
    static const bool sse2 = kernel::cpu_supports_sse2();
    if (avx2) return count_avx2(p, n);
    if (sse2) return count_sse2(p, n);
    return count_scalar(p, n);
}

#else

size_t count_newlines(const char* p, size_t n) noexcept {
    // Eight bytes at a time without SIMD instructions.
    size_t c = 0, i = 0;
    constexpr uint64_t kOnes = 0x0101010101010101ull, kHigh = 0x8080808080808080ull;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        __builtin_memcpy(&w, p + i, 8);
        const uint64_t x = w ^ (kOnes * '\n'); // zero bytes where '\n'
        const uint64_t z = ~(((x & ~kHigh) + ~kHigh) | x) & kHigh;
        c += static_cast<size_t>(__builtin_popcountll(z));
    }
    return c + count_scalar(p + i, n - i);
}

#endif

} // namespace fastlog::inspect
