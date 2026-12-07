#pragma once

// Small SIMD helpers for the inspector.

#include <cstddef>

namespace fastlog::inspect {

// Number of '\n' bytes in [p, p + n). AVX2 / SSE2 where available.
size_t count_newlines(const char* p, size_t n) noexcept;

} // namespace fastlog::inspect
