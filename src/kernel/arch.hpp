#pragma once

// SIMD only on x86, everything else uses the scalar paths (same results).
// FASTLOG_PORTABLE forces that on x86 so it gets tested without an ARM box

#if (defined(__x86_64__) || defined(__i386__)) && !defined(FASTLOG_PORTABLE)
#define FASTLOG_X86 1
#else
#define FASTLOG_X86 0
#endif
