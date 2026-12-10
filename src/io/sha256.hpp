#pragma once
// to check the binary we put on servers

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace fastlog::io {

class Sha256 {
public:
    Sha256();
    void update(const void* data, size_t n);
    std::string hex(); // ends the hash

private:
    void block(const unsigned char* p);
    uint32_t h_[8];
    unsigned char buf_[64] = {};
    size_t used_ = 0;
    uint64_t total_ = 0;
};

// empty if unreadable
std::string sha256_file(const std::filesystem::path& p);

} // namespace fastlog::io
