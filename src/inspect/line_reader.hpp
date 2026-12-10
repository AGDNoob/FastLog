#pragma once

// reads lines back by offset so the inspector never keeps text around

#include "../platform/platform.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace fastlog::inspect {

// Auto: utf-8 if valid, else cp1252
enum class SourceEncoding : uint8_t { Utf8, EightBit, Utf16LE, Utf16BE, Auto };

class LineReader {
public:
    static constexpr uint64_t kNone = UINT64_MAX;

    // data_start = after the BOM
    bool open(const std::filesystem::path& path, SourceEncoding enc, uint64_t data_start);
    std::string describe_error() const { return f_.describe_error(); }

    // without the line break. cut at max_source_bytes (*truncated). 8-bit is
    // treated as cp1252, invalid utf-8 bytes pass through as is
    std::string text_at(uint64_t offset, size_t max_source_bytes = 64 * 1024, bool* truncated = nullptr);

    // kNone at the ends
    uint64_t next_line_start(uint64_t offset);
    uint64_t prev_line_start(uint64_t offset);

private:
    int byte_at(uint64_t pos); // -1 past the end
    uint32_t unit_at(uint64_t pos);
    bool is_newline_at(uint64_t pos) { return unit_ == 1 ? byte_at(pos) == '\n' : unit_at(pos) == '\n'; }

    platform::InputFile f_;
    SourceEncoding enc_ = SourceEncoding::Utf8;
    uint64_t size_ = 0;
    uint64_t data_start_ = 0;
    int unit_ = 1;
    std::vector<char> win_;
    uint64_t win_off_ = 0;
    size_t win_len_ = 0;
};

uint32_t cp1252_to_unicode(unsigned char c) noexcept;
void append_utf8(std::string& s, uint32_t cp);

} // namespace fastlog::inspect
