#pragma once

// gzip (.gz) decompression, for rotated logs (app.log.1.gz). Own inflate
// (RFC 1951/1952) so the binaries stay dependency-free. Several gzip
// members in one file (as `cat a.gz b.gz` makes) are decompressed one
// after the other; the CRC-32 and length of each member are checked.

#include <cstdint>
#include <filesystem>
#include <string>

namespace fastlog::io {

// True if the file starts with the gzip magic bytes.
bool is_gzip_file(const std::filesystem::path& path);

// Decompresses `in` into `out` (created or truncated). Returns false and
// sets `error` on a read/write error or damaged data.
bool gunzip_file(const std::filesystem::path& in, const std::filesystem::path& out, std::string& error,
                 uint64_t* out_bytes = nullptr);

// Decompresses a gzip stream held in memory (tests).
bool gunzip_memory(const unsigned char* p, size_t n, std::string& out, std::string& error);

} // namespace fastlog::io
