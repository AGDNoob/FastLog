#pragma once

#include "inspect/result.hpp"

#include <array>
#include <cstdint>
#include <string>

namespace fastlog {

// Muss auf 64 bytes aligned sein wegen cache line bouncing bei multithreading
struct alignas(64) ChunkStats {
    uint64_t lines = 0;
    uint64_t empty_lines = 0;
    uint64_t line_length_sum = 0;
    uint64_t max_line_length = 0;
    uint64_t ascii_chars = 0;
    // Non-ASCII CHARACTERS (code points), not bytes: for UTF-8 the
    // analyzer subtracts continuation bytes, so "café" counts 1, not 2.
    // For 8-bit (non-UTF-8) files every byte >= 0x80 is one character.
    uint64_t non_ascii_chars = 0;
    uint64_t invalid_sequences = 0; // malformed UTF-8 / unpaired UTF-16 surrogates
    uint64_t crlf_count = 0;
    uint64_t lf_count = 0;
    std::array<uint64_t, 7> delimiters = {0}; // die üblichen verdächtigen: , ; : = \t | space
    
    void merge(const ChunkStats& other) noexcept {
        lines += other.lines;
        empty_lines += other.empty_lines;
        line_length_sum += other.line_length_sum;
        if (other.max_line_length > max_line_length) 
            max_line_length = other.max_line_length;
        ascii_chars += other.ascii_chars;
        non_ascii_chars += other.non_ascii_chars;
        invalid_sequences += other.invalid_sequences;
        crlf_count += other.crlf_count;
        lf_count += other.lf_count;
        for (int i = 0; i < 7; i++) delimiters[i] += other.delimiters[i];
    }
};

struct FileStats {
    // A file FastLog couldn't open (permissions, a lock the
    // sharing flags don't cover, a race where it disappeared
    // between directory listing and open, ...) used to come back as a
    // silently all-zero FileStats, printed as if it were a real empty
    // file with exit code 0. `status` lets callers (main.cpp) tell "this
    // file is genuinely empty" apart from "this file could not be read
    // at all" and report/exit accordingly.
    enum class Status : uint8_t { Ok, OpenFailed, ReadFailed };

    enum class Encoding : uint8_t { ASCII, UTF8, UTF16LE, UTF16BE, EightBit };

    std::string filename; // display name, UTF-8
    uint64_t total_bytes = 0;
    ChunkStats stats;
    bool has_bom = false;
    Encoding encoding = Encoding::ASCII;
    Status status = Status::Ok;
    std::string error_message; // populated iff status != Ok
    std::string path_utf8;      // full path as read (for reading lines back): for a
                                // .gz file, its decompressed copy in the temp directory
    std::string source_path_utf8; // the path as given / listed
    uint64_t compressed_bytes = 0; // size of the .gz file (0: not compressed)
    uint64_t data_start = 0;    // first byte after the BOM
    // Live mode: where the analysis stopped (the file size, or the end of
    // the last complete line), and a hash of the first head_len bytes, to
    // tell an appended file from a replaced one.
    uint64_t analyzed_end = 0;
    uint64_t head_hash = 0;
    uint32_t head_len = 0;
    bool byte_stats = true;     // false: only lines were inspected (fast search),
                                // the byte statistics in `stats` are not filled in
    inspect::Result insights;   // levels, keywords, matches (if inspected)

    bool ok() const noexcept { return status == Status::Ok; }

    double empty_line_percent() const noexcept {
        if (stats.lines == 0) return 0.0;
        return (static_cast<double>(stats.empty_lines) / stats.lines) * 100.0;
    }
    
    double avg_line_length() const noexcept {
        if (stats.lines == 0) return 0.0;
        return static_cast<double>(stats.line_length_sum) / stats.lines;
    }
    
    double ascii_ratio() const noexcept {
        uint64_t total = stats.ascii_chars + stats.non_ascii_chars;
        if (total == 0) return 100.0;
        return (static_cast<double>(stats.ascii_chars) / total) * 100.0;
    }
    
    // Mixed endings used to be reported as whichever was more frequent,
    // hiding e.g. a CRLF file with a few stray LF lines appended by
    // another tool. Now they're reported as what they are.
    std::string line_ending_str() const {
        if (stats.crlf_count == 0 && stats.lf_count == 0) return "N/A";
        if (stats.lf_count == 0) return "CRLF";
        if (stats.crlf_count == 0) return "LF";
        return "Mixed (" + std::to_string(stats.crlf_count) + " CRLF, " + std::to_string(stats.lf_count) + " LF)";
    }

    std::string encoding_str() const {
        switch (encoding) {
            case Encoding::ASCII: return has_bom ? "UTF-8 (BOM)" : "ASCII";
            case Encoding::UTF8: return has_bom ? "UTF-8 (BOM)" : "UTF-8";
            case Encoding::UTF16LE: return has_bom ? "UTF-16 LE" : "UTF-16 LE (no BOM)";
            case Encoding::UTF16BE: return has_bom ? "UTF-16 BE" : "UTF-16 BE (no BOM)";
            case Encoding::EightBit:
                // Not valid UTF-8: some 8-bit code page. Can't be told apart
                // reliably without a dictionary; CP1252/Latin-1 is by far the
                // most common source of such logs.
                return has_bom ? "UTF-8 (BOM, with invalid bytes)" : "8-bit (not UTF-8; e.g. Windows-1252/Latin-1)";
        }
        return "Unknown";
    }
};

struct AggregateStats {
    uint64_t total_files = 0;
    uint64_t total_bytes = 0;
    ChunkStats stats;
    
    void add(const FileStats& fs) noexcept {
        total_files++;
        total_bytes += fs.total_bytes;
        stats.merge(fs.stats);
    }
    
    double empty_line_percent() const noexcept {
        if (stats.lines == 0) return 0.0;
        return (static_cast<double>(stats.empty_lines) / stats.lines) * 100.0;
    }
    
    double avg_line_length() const noexcept {
        if (stats.lines == 0) return 0.0;
        return static_cast<double>(stats.line_length_sum) / stats.lines;
    }
    
    double ascii_ratio() const noexcept {
        uint64_t total = stats.ascii_chars + stats.non_ascii_chars;
        if (total == 0) return 100.0;
        return (static_cast<double>(stats.ascii_chars) / total) * 100.0;
    }
};

} // namespace fastlog
