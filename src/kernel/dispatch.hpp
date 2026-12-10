#pragma once

#include "arch.hpp"
#include "avx2.hpp"
#include "scalar.hpp"
#include "sse2.hpp"
#include "types.hpp"

#include <cstdlib>
#include <cstring>
#if FASTLOG_X86
#include <cpuid.h>
#include <immintrin.h>
#endif

namespace fastlog::kernel {

// <cpuid.h> works the same on mingw and linux
// public because the tests use them

// needs target("xsave") or gcc refuses to compile _xgetbv
#if FASTLOG_X86
__attribute__((target("xsave")))
inline unsigned long long read_xcr0() noexcept {
    return _xgetbv(0);
}
#endif

inline bool cpu_supports_sse2() noexcept {
#if !FASTLOG_X86
    return false;
#else
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d)) return false;
    return (d & bit_SSE2) != 0;
#endif
}

// CPUID only says the CPU can do AVX2, not that the OS saves YMM. without
// that you get #UD. so check OSXSAVE + XCR0 bits 1 and 2 too
inline bool cpu_supports_avx2() noexcept {
#if !FASTLOG_X86
    return false;
#else
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d)) return false;
    if (!(c & bit_OSXSAVE) || !(c & bit_AVX)) return false;
    // also compiled for POPCNT/BMI1. every AVX2 cpu has them but VMs like to hide stuff
    if (!(c & bit_POPCNT)) return false;
    if ((read_xcr0() & 0x6) != 0x6) return false;
    if (!__get_cpuid_count(7, 0, &a, &b, &c, &d)) return false;
    return (b & bit_AVX2) != 0 && (b & bit_BMI) != 0;
#endif
}

namespace detail {

// FASTLOG_KERNEL forces a kernel for tests (hidden on purpose). never picks one
// the CPU can't actually run
inline Kernel detect_kernel() noexcept {
    if (const char* forced = std::getenv("FASTLOG_KERNEL")) {
        if (std::strcmp(forced, "scalar") == 0) return Kernel::Scalar;
        if (std::strcmp(forced, "sse2") == 0 && cpu_supports_sse2()) return Kernel::SSE2;
        if (std::strcmp(forced, "avx2") == 0 && cpu_supports_avx2()) return Kernel::AVX2;
    }
    if (cpu_supports_avx2()) return Kernel::AVX2;
    if (cpu_supports_sse2()) return Kernel::SSE2;
    return Kernel::Scalar;
}

} // namespace detail

// magic static, resolved once
inline Kernel active_kernel() noexcept {
    static const Kernel k = detail::detect_kernel();
    return k;
}

inline void scan(const char* data, size_t len, ScanResult& r, ScanState& st) noexcept {
    switch (active_kernel()) {
#if FASTLOG_X86
        case Kernel::AVX2: avx2::scan(data, len, r, st); break;
        case Kernel::SSE2: sse2::scan(data, len, r, st); break;
#endif
        default: scalar::scan(data, len, r, st); break;
    }
}

inline ScanResult scan_all(const char* data, size_t len) noexcept {
    ScanResult r;
    ScanState st;
    scan(data, len, r, st);
    finish(r, st);
    return r;
}

} // namespace fastlog::kernel
