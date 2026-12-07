#pragma once

// Reads individual lines back from a file by offset -- for printing matches
// (and their context lines) and for the GUI's line list, so the inspector
// never has to keep line text in memory.

#include "../platform/platform.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace fastlog::inspect {

// Auto: UTF-8 if the line is valid UTF-8, else Windows-1252 (for files whose
// encoding wasn't determined, e.g. by a plain search).
enum class SourceEncoding : uint8_t { Utf8, EightBit, Utf16LE, Utf16BE, Auto };

class LineReader {
public:
    static constexpr uint64_t kNone = UINT64_MAX;

    // `data_start`: where text starts (after a BOM).
    bool open(const std::filesystem::path& path, SourceEncoding enc, uint64_t data_start);
    std::string describe_error() const { return f_.describe_error(); }

    // UTF-8 text of the line starting at `offset`, without its line break.
    // Source text beyond `max_source_bytes` is cut off (*truncated = true).
    // 8-bit text is converted from Windows-1252, UTF-16 decoded; invalid
    // UTF-8 bytes in a UTF-8 file are passed through unchanged.
    std::string text_at(uint64_t offset, size_t max_source_bytes = 64 * 1024, bool* truncated = nullptr);

    // Start of the line after / before the line starting at `offset`;
    // kNone at the end / beginning of the file.
    uint64_t next_line_start(uint64_t offset);
    uint64_t prev_line_start(uint64_t offset);

private:
    int byte_at(uint64_t pos);               // -1 past the end
    uint32_t unit_at(uint64_t pos);          // UTF-16 code unit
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

// Windows-1252 byte -> Unicode code point.
uint32_t cp1252_to_unicode(unsigned char c) noexcept;
void append_utf8(std::string& s, uint32_t cp);

} // namespace fastlog::inspect
