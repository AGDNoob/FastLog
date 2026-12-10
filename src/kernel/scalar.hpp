#pragma once

#include "types.hpp"

namespace fastlog::kernel::scalar {

// dumb byte-at-a-time reference. also the oracle the SIMD kernels get tested
// against, so keep it dumb
inline void scan(const char* data, size_t len, ScanResult& r, ScanState& st) noexcept {
    const uint64_t non_ascii_before = r.non_ascii_chars;
    int64_t line_start = -static_cast<int64_t>(st.open_line_bytes);
    detail::scan_bytes(data, 0, len, r, st, line_start, st.prev_byte);
    detail::end_piece(data, len, r, st, line_start, non_ascii_before);
}

} // namespace fastlog::kernel::scalar
