#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace fastlog::kernel {

// Result of scanning one contiguous, self-contained byte range that is
// guaranteed to start at a line boundary (either offset 0 of the file, or
// right after a '\n' that terminated the previous chunk -- see
// Analyzer::compute_chunk_bounds in analyzer.cpp).
//
// Every line that is *closed* by a '\n' inside the range is counted here.
// Any bytes after the last '\n' in the range (an unterminated trailing
// line fragment) are reported via `tail_len` instead of being counted as a
// line -- the caller folds that in exactly once, for the whole file, after
// merging all chunks (see Analyzer::analyze_file). This replaces the two
// near-duplicate "if (data[size-1] != '\n')" blocks that existed in the
// pre-rewrite single- and multi-threaded code paths with a single
// chunk-count-independent code path.
struct ScanResult {
    uint64_t lines = 0;            // fully closed lines only
    uint64_t empty_lines = 0;
    uint64_t line_length_sum = 0;
    uint64_t max_line_length = 0;
    uint64_t crlf_count = 0;
    uint64_t lf_count = 0;         // '\n' not preceded by '\r'
    uint64_t ascii_chars = 0;
    uint64_t non_ascii_chars = 0;
    // Same 7 delimiters, same order, as ChunkStats::delimiters in
    // stats.hpp: , ; : = \t | space.
    std::array<uint64_t, 7> delimiters{};

    // Bytes in [range_end - tail_len, range_end) that form an unterminated
    // final line (no trailing '\n' found in this range). Always 0 unless
    // this was the very last chunk scanned for the file (chunk boundaries
    // are newline-snapped, so only the true end of the file can end
    // mid-line -- see compute_chunk_bounds's doc comment).
    uint64_t tail_len = 0;

    void merge(const ScanResult& o) noexcept {
        lines += o.lines;
        empty_lines += o.empty_lines;
        line_length_sum += o.line_length_sum;
        if (o.max_line_length > max_line_length) max_line_length = o.max_line_length;
        crlf_count += o.crlf_count;
        lf_count += o.lf_count;
        ascii_chars += o.ascii_chars;
        non_ascii_chars += o.non_ascii_chars;
        for (int i = 0; i < 7; ++i) delimiters[i] += o.delimiters[i];
        // tail_len is intentionally NOT summed here -- it is meaningful
        // only for whichever single chunk actually reaches the end of the
        // file; see Analyzer::analyze_file for how it is picked out after
        // merging.
    }

    bool operator==(const ScanResult& o) const noexcept {
        return lines == o.lines && empty_lines == o.empty_lines &&
               line_length_sum == o.line_length_sum && max_line_length == o.max_line_length &&
               crlf_count == o.crlf_count && lf_count == o.lf_count &&
               ascii_chars == o.ascii_chars && non_ascii_chars == o.non_ascii_chars &&
               delimiters == o.delimiters && tail_len == o.tail_len;
    }
};

enum class Kernel : uint8_t { Scalar, SSE2, AVX2 };

inline const char* kernel_name(Kernel k) noexcept {
    switch (k) {
        case Kernel::Scalar: return "scalar";
        case Kernel::SSE2: return "sse2";
        case Kernel::AVX2: return "avx2";
    }
    return "unknown";
}

} // namespace fastlog::kernel
