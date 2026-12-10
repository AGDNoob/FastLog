#pragma once

// deleted on normal exit or with remove_temp_file()

#include <cstdint>
#include <filesystem>
#include <string>

namespace fastlog::io {

std::filesystem::path new_temp_file(const std::string& suffix);

constexpr uint64_t kMinFreeBytes = 1ull << 30;

std::string size_text(uint64_t bytes);
void remove_temp_file(const std::filesystem::path& p);
void remove_all_temp_files();

} // namespace fastlog::io
