#pragma once

#include "types.hpp"

namespace fastlog::kernel::scalar {

// Obviously-correct, byte-at-a-time reference implementation. This is both
// the portable fallback and, more importantly, the test oracle that
// sse2::scan and avx2::scan are checked against (see tests/test_fastlog.cpp)
// -- it deliberately does nothing clever so that its correctness is easy to
// verify by inspection.
//
// Streaming: may be called any number of times with consecutive pieces of
// one stream and the same `st`; call kernel::finish() after the last one.
inline void scan(const char* data, size_t len, ScanResult& r, ScanState& st) noexcept {
    const uint64_t non_ascii_before = r.non_ascii_chars;
    int64_t line_start = -static_cast<int64_t>(st.open_line_bytes);
    detail::scan_bytes(data, 0, len, r, st, line_start, st.prev_byte);
    detail::end_piece(data, len, r, st, line_start, non_ascii_before);
}

} // namespace fastlog::kernel::scalar
