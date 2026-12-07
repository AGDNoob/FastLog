#pragma once

// Everything the command line version prints: statistics, matching lines
// (with context), the --summary report, and JSON.

#include "../inspect/inspector.hpp"
#include "../stats.hpp"

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace fastlog::cli {

enum class Mode {
    Stats,   // default: statistics + error/warning counts
    Lines,   // print selected lines (search / level filter)
    Count,   // number of selected lines per file
    Files,   // names of files with selected lines
    Summary, // levels, keywords, frequent errors, where they are
};

struct Config {
    Mode mode = Mode::Stats;
    bool json = false;
    bool color = false;
    bool multi_file = false;      // print file names in front of lines
    uint64_t max_count = UINT64_MAX;
    unsigned before = 0, after = 0; // context lines
    size_t top = 10;              // groups in the summary
    // For highlighting search hits in printed lines (same rules as the query).
    std::vector<std::string> search;
    inspect::CaseMode case_mode = inspect::CaseMode::Smart;
    bool whole_word = false;
};

// Buffered stdout writer (std::cout is slow for millions of lines).
class Out {
public:
    explicit Out(FILE* f) : f_(f) { buf_.reserve(1 << 16); }
    ~Out() { flush(); }
    Out& operator<<(std::string_view s) {
        buf_.append(s.data(), s.size());
        if (buf_.size() >= (1 << 16)) flush();
        return *this;
    }
    Out& operator<<(char c) {
        buf_ += c;
        return *this;
    }
    void flush() {
        if (!buf_.empty()) std::fwrite(buf_.data(), 1, buf_.size(), f_);
        buf_.clear();
        std::fflush(f_);
    }

private:
    FILE* f_;
    std::string buf_;
};

std::string format_number(uint64_t n);
std::string format_bytes(uint64_t bytes);

void print_stats(Out& out, const FileStats& s);
void print_aggregate(Out& out, const std::vector<FileStats>& ok_files);
void print_lines(Out& out, const FileStats& s, const Config& cfg);
void print_summary(Out& out, const FileStats& s, const Config& cfg);
void print_summary_total(Out& out, const std::vector<FileStats>& ok_files);
void print_json(Out& out, const std::vector<FileStats>& files, const Config& cfg, const char* version);

} // namespace fastlog::cli
