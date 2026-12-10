#pragma once

// Everything the command line version prints: statistics, matching lines
// (with context), the --summary report, and JSON.

#include "../inspect/inspector.hpp"
#include "../inspect/line_reader.hpp"
#include "../stats.hpp"

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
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
    bool only_matching = false;   // -o: print the matching parts, not whole lines
    uint64_t max_count = UINT64_MAX;
    unsigned before = 0, after = 0; // context lines
    size_t top = 10;              // groups in the summary
    // For highlighting hits in printed lines.
    const inspect::Query* query = nullptr;
    // --baseline: group patterns known from an earlier run; others are "new".
    bool have_baseline = false;
    std::unordered_set<std::string> baseline;
};

// Buffered stdout writer (std::cout is slow for millions of lines).
class Out {
public:
    explicit Out(FILE* f) : f_(f) { buf_.reserve(1 << 16); }
    // Collects into `s` instead (formatting on other threads).
    explicit Out(std::string* s) : f_(nullptr), str_(s) { buf_.reserve(1 << 16); }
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
        if (str_) {
            str_->append(buf_);
            buf_.clear();
            return;
        }
        if (!buf_.empty()) std::fwrite(buf_.data(), 1, buf_.size(), f_);
        buf_.clear();
        std::fflush(f_);
    }

private:
    FILE* f_;
    std::string* str_ = nullptr;
    std::string buf_;
};

std::string format_number(uint64_t n);
std::string format_bytes(uint64_t bytes);

void print_stats(Out& out, const FileStats& s);
void print_aggregate(Out& out, const std::vector<FileStats>& ok_files);
void print_lines(Out& out, const FileStats& s, const Config& cfg);

// Prints the selected lines of one file as the analysis finds them (it
// hands them over in file order, see AnalyzeOptions::sink), so they need
// not be kept in memory: the same output as print_lines.
class LinePrinter : public inspect::MatchSink {
public:
    LinePrinter(Out& out, const Config& cfg, std::string filename);
    ~LinePrinter() override;
    void begin(const std::string& path_utf8, uint64_t data_start, int utf16) override;
    void open(const std::string& path_utf8, inspect::SourceEncoding enc, uint64_t data_start);
    void match(const inspect::Match& m) override;
    // After the last match (prints its context lines).
    void finish();

private:
    void print_pending(uint64_t next_line);
    // Lines without context lines are collected in batches and formatted
    // on several threads (reading each line back and highlighting it is
    // most of the work for large outputs); they are written in order.
    struct Batch;
    struct Workers;
    void submit();
    void write_ready(bool all);
    void format_batch(Batch& b, inspect::LineReader& rd, inspect::Highlighter* hl) const;
    std::vector<inspect::Match> batch_;
    std::unique_ptr<Workers> workers_;
    std::string path_;
    inspect::SourceEncoding enc_ = inspect::SourceEncoding::Auto;
    uint64_t data_start_ = 0;

    Out& out_;
    const Config& cfg_;
    std::string filename_;
    std::unique_ptr<inspect::LineReader> rd_;
    std::unique_ptr<inspect::Highlighter> hl_;
    bool failed_ = false;
    bool have_pending_ = false;
    inspect::Match pending_;
    uint64_t last_printed_ = 0; // line number; 0 = nothing yet
    uint64_t count_ = 0;
};
// Matching lines of several files as one list, ordered by timestamp.
void print_merged(Out& out, const std::vector<FileStats>& files, const Config& cfg);
void print_summary(Out& out, const FileStats& s, const Config& cfg);
void print_summary_total(Out& out, const std::vector<FileStats>& ok_files);
void print_json(Out& out, const std::vector<FileStats>& files, const Config& cfg, const char* version);

} // namespace fastlog::cli
