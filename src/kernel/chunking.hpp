#pragma once

#include <cstddef>
#include <cstring>
#include <vector>

namespace fastlog::kernel {

// Splits [0, size) into up to `max_chunks` byte ranges, each starting
// right after a '\n' (the first one starts at 0), so that every chunk
// except possibly the last contains only complete, self-terminated lines.
// No line -- and no "\r\n" pair -- ever spans a chunk boundary, which is
// what lets scan_range() merge chunk results with plain addition instead
// of needing head/tail stitching.
//
// Returns `max_chunks + 1` offsets: chunk i covers [result[i], result[i+1]).
// A chunk with result[i] == result[i+1] is empty and should be skipped by
// the caller (this happens when there are fewer newlines than requested
// chunks, or right after the last newline in the file has been consumed).
//
// Implementation note / deliberate deviation from the plan's pseudocode:
// the plan sketches one independent `memchr(data + nominal_k, '\n', size -
// nominal_k)` call per boundary k. That is correct but can degrade to
// O(max_chunks * size) work on a pathological input with no newlines (or
// one enormous line): each of the K-1 independent memchr calls would then
// scan all the way to the end of the file on its own. This version keeps
// a single monotonically-advancing `cursor` across all boundaries, so the
// total memchr work across the whole function is bounded by O(size) --
// each byte of the file is examined at most once, no matter how many
// chunks are requested. The moment no further '\n' is found, every
// remaining boundary is filled in with `size` in O(1) each instead of
// re-scanning the same newline-free remainder once per boundary.
inline std::vector<size_t> compute_chunk_bounds(const char* data, size_t size, size_t max_chunks) {
    std::vector<size_t> starts;
    if (max_chunks == 0) max_chunks = 1;
    starts.reserve(max_chunks + 1);
    starts.push_back(0);

    size_t cursor = 0;
    for (size_t k = 1; k < max_chunks; ++k) {
        size_t nominal = size * k / max_chunks;
        if (cursor < nominal) cursor = nominal;

        if (cursor >= size) {
            starts.push_back(size); // degenerate empty tail chunk
            continue;
        }

        const void* p = std::memchr(data + cursor, '\n', size - cursor);
        if (!p) {
            // No more '\n' anywhere in the remainder of the file: every
            // further boundary (including this one) collapses to `size`.
            // Fill them all in without another scan.
            for (size_t j = k; j < max_chunks; ++j) starts.push_back(size);
            starts.push_back(size);
            return starts;
        }

        size_t nl_pos = static_cast<const char*>(p) - data;
        cursor = nl_pos + 1;
        starts.push_back(cursor);
    }

    starts.push_back(size);
    return starts;
}

} // namespace fastlog::kernel
