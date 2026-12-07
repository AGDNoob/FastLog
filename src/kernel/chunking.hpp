#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace fastlog::kernel {

// Splits the byte range [begin, end) into up to `max_chunks` sub-ranges,
// each starting right after a '\n' (the first one starts at `begin`), so
// every chunk except possibly the last contains only complete,
// self-terminated lines. No line -- and no "\r\n" pair or multi-byte UTF-8
// sequence -- ever spans a chunk boundary, which is what lets per-chunk
// scan results be merged by plain addition.
//
// `next_line_start(from)` must return the offset just past the first '\n'
// at or after `from`, or `end` if there is none. Taking it as a callback
// lets the same, tested logic run over an in-memory buffer (tests) and
// over a file read in small windows (analyzer.cpp), where the file is
// never mapped as a whole.
//
// Returns `max_chunks + 1` offsets: chunk i covers [result[i], result[i+1]).
// A chunk with result[i] == result[i+1] is empty and should be skipped.
//
// A single monotonically-advancing cursor keeps the total newline search
// O(size) even for pathological input (no newlines, one huge line): once
// no further '\n' exists, every remaining boundary is filled with `end`
// without searching the same remainder again.
template <class NextLineStart>
std::vector<uint64_t> compute_chunk_bounds(uint64_t begin, uint64_t end, size_t max_chunks,
                                           NextLineStart&& next_line_start) {
    std::vector<uint64_t> starts;
    if (max_chunks == 0) max_chunks = 1;
    starts.reserve(max_chunks + 1);
    starts.push_back(begin);

    const uint64_t size = end - begin;
    uint64_t cursor = begin;
    for (size_t k = 1; k < max_chunks; ++k) {
        // size*k/max_chunks without overflowing 64 bits for huge files.
        uint64_t nominal = begin + (size / max_chunks) * k + (size % max_chunks) * k / max_chunks;
        if (cursor < nominal) cursor = nominal;
        if (cursor >= end) {
            starts.push_back(end);
            continue;
        }
        cursor = next_line_start(cursor);
        if (cursor >= end) {
            for (size_t j = k; j <= max_chunks; ++j) starts.push_back(end);
            return starts;
        }
        starts.push_back(cursor);
    }
    starts.push_back(end);
    return starts;
}

// In-memory convenience overload over data[0..size).
inline std::vector<uint64_t> compute_chunk_bounds(const char* data, size_t size, size_t max_chunks) {
    return compute_chunk_bounds(0, size, max_chunks, [&](uint64_t from) -> uint64_t {
        const void* p = std::memchr(data + from, '\n', size - from);
        return p ? static_cast<uint64_t>(static_cast<const char*>(p) - data) + 1 : size;
    });
}

} // namespace fastlog::kernel
