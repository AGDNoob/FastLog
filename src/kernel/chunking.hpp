#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace fastlog::kernel {

// splits [begin, end) right after '\n's so no line/CRLF/utf-8 sequence ever
// crosses a chunk boundary -> chunk results can just be added up.
// next_line_start is a callback so tests can run it on memory and the analyzer
// on a file read in small windows.
// returns max_chunks + 1 offsets, empty chunks (a == b) should be skipped.
// single forward cursor so it stays O(size) even with no newlines at all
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
        // size*k/max_chunks without 64-bit overflow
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

inline std::vector<uint64_t> compute_chunk_bounds(const char* data, size_t size, size_t max_chunks) {
    return compute_chunk_bounds(0, size, max_chunks, [&](uint64_t from) -> uint64_t {
        const void* p = std::memchr(data + from, '\n', size - from);
        return p ? static_cast<uint64_t>(static_cast<const char*>(p) - data) + 1 : size;
    });
}

} // namespace fastlog::kernel
