#pragma once

// Temporary files (decompressed .gz logs). They are deleted when the
// process ends normally, or earlier with remove_temp_file().

#include <filesystem>
#include <string>

namespace fastlog::io {

std::filesystem::path new_temp_file(const std::string& suffix);
void remove_temp_file(const std::filesystem::path& p);
void remove_all_temp_files();

} // namespace fastlog::io
