#pragma once

#include "avx2.hpp"
#include "scalar.hpp"
#include "sse2.hpp"
#include "types.hpp"

#include <cstdlib>
#include <cstring>

#ifdef _WIN32
    #include <intrin.h>
#endif

namespace fastlog::kernel {

// CPU feature detection: same logic that lived in the pre-rewrite
// simd.hpp, moved here. simd.hpp itself is gone -- everything that used
// it now goes through this dispatcher.
//
// cpu_supports_sse2/avx2 are deliberately NOT hidden in a `detail`
// namespace: "can this machine actually run kernel X" is a legitimate
// query in its own right (tests/test_fastlog.cpp uses it to decide which
// kernels it can safely exercise directly, and it is the natural building
// block for a future `--version`-style diagnostic).

#ifdef _WIN32
// Needs its own __attribute__((target("xsave"))) function: calling
// _xgetbv from a plain (non-targeted) function fails to compile ("target
// specific option mismatch"), the same reason hsum_avx2 etc. are pulled
// out of their callers instead of inlined.
__attribute__((target("xsave")))
inline unsigned long long read_xcr0() noexcept {
    return _xgetbv(0);
}
#endif

inline bool cpu_supports_sse2() noexcept {
#ifdef _WIN32
    // Effectively guaranteed on x86-64 (part of the baseline ABI), but
    // checked explicitly rather than assumed.
    int info[4];
    __cpuid(info, 1);
    return (info[3] & (1 << 26)) != 0;
#else
    __builtin_cpu_init();
    return __builtin_cpu_supports("sse2");
#endif
}

// CPUID leaf 7 EBX bit 5 only says the CPU implements AVX2; it says
// nothing about whether the OS enabled the extended register state AVX2
// needs. Executing an AVX2 instruction when the OS hasn't done that
// raises #UD, not a graceful fallback. Two prerequisites, per the
// Intel/AMD manuals: CPUID.1:ECX.OSXSAVE (bit 27), and XGETBV(XCR0) bits
// 1 (SSE) + 2 (AVX) both set. The Linux path doesn't need this --
// __builtin_cpu_supports("avx2") goes through glibc's own detection,
// which already accounts for OS support.
inline bool cpu_supports_avx2() noexcept {
#ifdef _WIN32
    int info[4];
    __cpuid(info, 0);
    if (info[0] < 1) return false;

    __cpuid(info, 1);
    bool osxsave = (info[2] & (1 << 27)) != 0;
    bool has_avx = (info[2] & (1 << 28)) != 0;
    if (!osxsave || !has_avx) return false;

    unsigned long long xcr0 = read_xcr0();
    if ((xcr0 & 0x6) != 0x6) return false;

    __cpuid(info, 0);
    if (info[0] < 7) return false;
    __cpuidex(info, 7, 0);
    return (info[1] & (1 << 5)) != 0; // AVX2 = EBX bit 5
#else
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2");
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
        case Kernel::AVX2: avx2::scan(data, len, r, st); break;
        case Kernel::SSE2: sse2::scan(data, len, r, st); break;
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
