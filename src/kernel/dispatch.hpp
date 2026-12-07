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

// CPU feature detection, one implementation for every OS: GCC's <cpuid.h>
// works the same on MinGW and Linux.
//
// cpu_supports_sse2/avx2 are deliberately public: tests/test_fastlog.cpp
// uses them to decide which kernels it can safely run on this machine.

// Needs its own target("xsave") function: _xgetbv from a non-targeted
// function fails to compile ("target specific option mismatch").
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
    // Part of the x86-64 baseline, but checked rather than assumed.
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d)) return false;
    return (d & bit_SSE2) != 0;
#endif
}

// CPUID leaf 7 EBX bit 5 only says the CPU implements AVX2, not that
// the OS saves/restores the YMM registers. Executing AVX2 without OS
// support raises #UD (crash), not a graceful fallback. Prerequisites per
// the Intel/AMD manuals: CPUID.1:ECX.OSXSAVE and AVX, and XCR0 bits 1
// (SSE) + 2 (AVX) set. Checked explicitly on every OS.
inline bool cpu_supports_avx2() noexcept {
#if !FASTLOG_X86
    return false;
#else
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d)) return false;
    if (!(c & bit_OSXSAVE) || !(c & bit_AVX)) return false;
    // the AVX2 code is also compiled for POPCNT and BMI1 (every AVX2 CPU
    // has them, but a virtual machine may hide them)
    if (!(c & bit_POPCNT)) return false;
    if ((read_xcr0() & 0x6) != 0x6) return false;
    if (!__get_cpuid_count(7, 0, &a, &b, &c, &d)) return false;
    return (b & bit_AVX2) != 0 && (b & bit_BMI) != 0;
#endif
}

namespace detail {

// Resolves the fastest kernel this CPU/OS combination can safely execute,
// or honors an explicit FASTLOG_KERNEL override -- a hidden switch (not a
// documented CLI flag) that exists so tests can force each kernel path on
// a single machine (see tests/test_fastlog.cpp) instead of the SSE2 path
// only ever being exercised on hardware that lacks AVX2, which in
// practice would mean it never gets tested at all on modern CPUs. An
// override for a kernel the CPU can't actually run is never honored (it
// silently falls back to auto-detection) -- this must never be able to
// select an unsafe kernel.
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

// Resolved exactly once via a function-local static (thread-safe by
// the C++11 magic-statics guarantee), not a hand-rolled cache read and
// written from every worker thread with no synchronization.
inline Kernel active_kernel() noexcept {
    static const Kernel k = detail::detect_kernel();
    return k;
}

// Single entry point used by the rest of the codebase. Dispatches once
// per call to whichever kernel active_kernel() resolved to; the cost of
// that dispatch is negligible next to the O(len) work inside (callers
// feed it blocks of ~1 MiB). Streaming semantics: see ScanState.
inline void scan(const char* data, size_t len, ScanResult& r, ScanState& st) noexcept {
    switch (active_kernel()) {
#if FASTLOG_X86
        case Kernel::AVX2: avx2::scan(data, len, r, st); break;
        case Kernel::SSE2: sse2::scan(data, len, r, st); break;
#endif
        default: scalar::scan(data, len, r, st); break;
    }
}

// Convenience: scans one complete, self-contained buffer.
inline ScanResult scan_all(const char* data, size_t len) noexcept {
    ScanResult r;
    ScanState st;
    scan(data, len, r, st);
    finish(r, st);
    return r;
}

} // namespace fastlog::kernel
