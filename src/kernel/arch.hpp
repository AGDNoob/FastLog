#pragma once

// Which SIMD code is compiled in. The SSE2/AVX2 kernels and the AVX2
// multi-literal matcher exist for x86 / x86-64 only; everywhere else (ARM64
// Linux, Apple Silicon, RISC-V, ...) the scalar code paths are used, which
// produce identical results.
//
// -DFASTLOG_PORTABLE forces the non-x86 configuration on an x86 machine, so
// that configuration is compiled and tested without an ARM toolchain.

#if (defined(__x86_64__) || defined(__i386__)) && !defined(FASTLOG_PORTABLE)
#define FASTLOG_X86 1
#else
#define FASTLOG_X86 0
#endif
