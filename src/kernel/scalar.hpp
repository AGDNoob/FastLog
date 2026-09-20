#pragma once

#include "types.hpp"

namespace fastlog::kernel::scalar {

// Obviously-correct, byte-at-a-time reference implementation. This is both
// the portable fallback for CPUs without SSE2/AVX2 (in practice, none on
// x86-64) and, more importantly, the test oracle that sse2::scan_range and
// avx2::scan_range are checked against (see tests/test_fastlog.cpp) -- it
// deliberately does nothing clever so that its correctness is easy to
// verify by inspection.
inline ScanResult scan_range(const char* data, size_t len) noexcept {
    ScanResult r;
    size_t line_start = 0;

    for (size_t i = 0; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(data[i]);
        switch (c) {
            case ',': r.delimiters[0]++; break;
            case ';': r.delimiters[1]++; break;
            case ':': r.delimiters[2]++; break;
            case '=': r.delimiters[3]++; break;
            case '\t': r.delimiters[4]++; break;
            case '|': r.delimiters[5]++; break;
            case ' ': r.delimiters[6]++; break;
            default: break;
        }
        // A byte is ASCII iff its high bit is clear -- this
        // counts '\n' and '\r' as ASCII (they are), unlike the pre-rewrite
        // formula `size - non_ascii - newlines` which excluded newlines
        // and never accounted for '\r' at all.
        if (c >= 0x80) r.non_ascii_chars++;

        if (c == '\n') {
            size_t line_len = i - line_start;
            if (line_len > 0 && data[i - 1] == '\r') {
                r.crlf_count++;
                line_len--;
            } else {
                r.lf_count++;
            }
            r.line_length_sum += line_len;
            if (line_len > r.max_line_length) r.max_line_length = line_len;
            if (line_len == 0) r.empty_lines++;
            r.lines++;
            line_start = i + 1;
        }
    }

    r.ascii_chars = len - r.non_ascii_chars;
    r.tail_len = len - line_start;
    return r;
}

} // namespace fastlog::kernel::scalar
