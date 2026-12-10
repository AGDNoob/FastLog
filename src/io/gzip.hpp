#pragma once

// own inflate so we don't need zlib. multi-member files (cat a.gz b.gz) work,
// crc + length get checked

#include <cstdint>
#include <filesystem>
#include <string>

namespace fastlog::io {

bool is_gzip_file(const std::filesystem::path& path);

bool gunzip_file(const std::filesystem::path& in, const std::filesystem::path& out, std::string& error,
                 uint64_t* out_bytes = nullptr);

// tests only
bool gunzip_memory(const unsigned char* p, size_t n, std::string& out, std::string& error);

} // namespace fastlog::io
