#include "analyzer.hpp"
#include "platform/platform.hpp"
#include "pool.hpp"
#include <iostream>
#include <iomanip>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace fastlog;

constexpr const char* VERSION = "1.0.0";
constexpr const char* GITHUB_REPO = "AGDNoob/FastLog";

constexpr const char* DELIM_NAMES[] = {"','", "';'", "':'", "'='", "'\\t'", "'|'", "' '"};

std::string format_number(uint64_t num) {
    if (num == 0) return "0";
    std::string result = std::to_string(num);
    int pos = static_cast<int>(result.length()) - 3;
    while (pos > 0) {
        result.insert(pos, ",");
        pos -= 3;
    }
    return result;
}

std::string format_bytes(uint64_t bytes) {
    constexpr const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int idx = 0;
    double size = static_cast<double>(bytes);
    while (size >= 1024.0 && idx < 4) { size /= 1024.0; idx++; }
    
    char buf[32];
    if (idx == 0) snprintf(buf, sizeof(buf), "%llu %s", (unsigned long long)bytes, units[0]);
    else snprintf(buf, sizeof(buf), "%.2f %s", size, units[idx]);
    return buf;
}

void print_top_delimiters(const std::array<uint64_t, 7>& counts) {
    std::array<std::pair<uint64_t, int>, 7> sorted;
    for (int i = 0; i < 7; i++) sorted[i] = {counts[i], i};
    std::partial_sort(sorted.begin(), sorted.begin() + 3, sorted.end(),
        [](const auto& a, const auto& b) { return a.first > b.first; });
    
    std::cout << "top_delimiters:";
    for (int i = 0; i < 3 && sorted[i].first > 0; i++) {
        std::cout << " " << DELIM_NAMES[sorted[i].second];
    }
    std::cout << "\n";
}

// An unreadable file now carries a real status/reason instead of
// silently looking like an empty one; report it as an error on stderr
// instead of printing zeroed-out stats as if the scan had succeeded.
void print_error(const FileStats& s) {
    std::cerr << "file=" << s.filename << "\n"
              << "error=" << s.error_message << "\n";
}

void print_stats(const FileStats& s) {
    std::cout << "file=" << s.filename << "\n"
              << "lines=" << format_number(s.stats.lines) << "\n"
              << "bytes=" << format_bytes(s.total_bytes) << "\n"
              << "empty_lines=" << std::fixed << std::setprecision(1) << s.empty_line_percent() << "%\n"
              << "avg_line_length=" << std::fixed << std::setprecision(1) << s.avg_line_length() << "\n"
              << "max_line_length=" << format_number(s.stats.max_line_length) << "\n"
              << "encoding=" << s.encoding_str() << "\n"
              << "line_ending=" << s.line_ending_str() << "\n";
    // Malformed sequences inside a file that otherwise claims Unicode
    // (UTF-8 BOM, UTF-16) are worth flagging; for plain 8-bit files the
    // encoding line already says "not UTF-8".
    if (s.stats.invalid_sequences > 0 && (s.has_bom || s.encoding == FileStats::Encoding::UTF16LE ||
                                          s.encoding == FileStats::Encoding::UTF16BE)) {
        std::cout << "invalid_sequences=" << format_number(s.stats.invalid_sequences) << "\n";
    }
    print_top_delimiters(s.stats.delimiters);
    std::cout << "ascii_ratio=" << std::fixed << std::setprecision(2) << s.ascii_ratio() << "%\n";
}

void print_aggregate(const AggregateStats& a) {
    std::cout << "=== AGGREGATE STATS ===\n"
              << "files=" << format_number(a.total_files) << "\n"
              << "total_lines=" << format_number(a.stats.lines) << "\n"
              << "total_bytes=" << format_bytes(a.total_bytes) << "\n"
              << "empty_lines=" << std::fixed << std::setprecision(1) << a.empty_line_percent() << "%\n"
              << "avg_line_length=" << std::fixed << std::setprecision(1) << a.avg_line_length() << "\n"
              << "max_line_length=" << format_number(a.stats.max_line_length) << "\n";
    print_top_delimiters(a.stats.delimiters);
    std::cout << "ascii_ratio=" << std::fixed << std::setprecision(2) << a.ascii_ratio() << "%\n";
}

void print_version() {
    std::cout << "FastLog v" << VERSION << "\n"
              << "Ultra High-Performance Text Analyzer\n"
              << "https://github.com/" << GITHUB_REPO << "\n";
}

void check_update() {
    std::cout << "Checking for updates...\n";
    const std::string latest = platform::fetch_latest_version(GITHUB_REPO);
    if (latest.empty()) {
        std::cerr << "Could not check for updates. Check your internet connection.\n"
                  << "Releases: https://github.com/" << GITHUB_REPO << "/releases/latest\n";
        return;
    }
    if (latest == VERSION) {
        std::cout << "You're running the latest version (v" << VERSION << ")\n";
    } else {
        std::cout << "New version available: v" << latest << " (current: v" << VERSION << ")\n"
                  << "Download: https://github.com/" << GITHUB_REPO << "/releases/latest\n";
    }
}

namespace {

void print_usage(std::ostream& os) {
    os << "FastLog v" << VERSION << " - Ultra High-Performance Text Analyzer\n\n"
       << "Usage:\n"
       << "  fastlog [options] <path>...    Analyze files and/or directories\n\n"
       << "  Directories are scanned recursively for text files; several paths\n"
       << "  can be given and are reported together with aggregate stats.\n\n"
       << "Options:\n"
       << "  --flat           Don't descend into subdirectories\n"
       << "  -j, --threads N  Use N worker threads (default: all logical cores)\n"
       << "  --time           Print elapsed time and throughput to stderr\n"
       << "  -h, --help       Show this help\n"
       << "  -v, --version    Show version info\n"
       << "  --update         Check for updates\n"
       << "  --               Treat all following arguments as paths\n";
}

std::filesystem::path path_from_utf8(const std::string& s) {
    return std::filesystem::u8path(s);
}

// Upper bound on --threads: without one, `--threads 4000000000` tried to
// create billions of OS threads (observed >700k before it was killed).
constexpr long kMaxThreads = 256;

bool parse_threads(const std::string& value, unsigned& out) {
    char* end = nullptr;
    long v = std::strtol(value.c_str(), &end, 10);
    if (value.empty() || *end != '\0' || v <= 0) return false;
    out = static_cast<unsigned>(std::min(v, kMaxThreads));
    return true;
}

} // anonymous namespace

int main(int argc, char* argv[]) {
    std::ios::sync_with_stdio(false);
    platform::init_console();

    // ---- Argument parsing: flags anywhere, several paths, "--" ends flags,
    // unknown flags are an error (they used to be silently ignored,
    // so a typo like "--flta" quietly did a full recursive scan).
    const std::vector<std::string> args = platform::utf8_args(argc, argv);
    bool recursive = true;
    bool show_time = false;
    unsigned requested_threads = 0; // 0 = hardware_concurrency()
    std::vector<std::string> paths;
    bool flags_done = false;

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (flags_done || a.empty() || a[0] != '-' || a == "-") {
            paths.push_back(a);
            continue;
        }
        if (a == "--") {
            flags_done = true;
        } else if (a == "-h" || a == "--help") {
            print_usage(std::cout);
            return 0;
        } else if (a == "-v" || a == "--version") {
            print_version();
            return 0;
        } else if (a == "--update") {
            check_update();
            return 0;
        } else if (a == "--flat") {
            recursive = false;
        } else if (a == "--time") {
            show_time = true;
        } else if (a == "--threads" || a == "-j") {
            if (i + 1 >= args.size() || !parse_threads(args[i + 1], requested_threads)) {
                std::cerr << "Error: " << a << " expects a positive number\n";
                return 2;
            }
            ++i;
        } else if (a.rfind("--threads=", 0) == 0) {
            if (!parse_threads(a.substr(10), requested_threads)) {
                std::cerr << "Error: --threads expects a positive number\n";
                return 2;
            }
        } else {
            std::cerr << "Error: unknown option '" << a << "' (see --help)\n";
            return 2;
        }
    }

    if (paths.empty()) {
        print_usage(std::cerr);
        return 1;
    }

    unsigned hw_threads = std::thread::hardware_concurrency();
    if (hw_threads == 0) hw_threads = 4;
    ThreadPool pool(requested_threads > 0 ? requested_threads : hw_threads);

    const auto t0 = std::chrono::steady_clock::now();
    bool any_failed = false;

    try {
        // ---- Collect every file to analyze. With one path, names are
        // reported relative to it (or just the file name); with several,
        // they're prefixed with the path as given, so they stay unique.
        const bool multi = paths.size() > 1;
        std::vector<InputEntry> entries;
        for (const std::string& p : paths) {
            const std::filesystem::path path = path_from_utf8(p);
            std::error_code ec;
            const auto st = std::filesystem::status(path, ec);
            if (ec || !std::filesystem::exists(st)) {
                std::cerr << "Error: Path does not exist: " << p << "\n";
                any_failed = true;
                continue;
            }
            if (std::filesystem::is_directory(st)) {
                std::string prefix;
                if (multi) {
                    prefix = p;
                    if (prefix.back() != '/' && prefix.back() != '\\') {
                        prefix += static_cast<char>(std::filesystem::path::preferred_separator);
                    }
                }
                auto listed = Analyzer::list_directory(path, recursive, prefix);
                entries.insert(entries.end(), std::make_move_iterator(listed.begin()),
                               std::make_move_iterator(listed.end()));
            } else {
                // Explicitly named files are always analyzed, whatever
                // their extension.
                uint64_t size = std::filesystem::file_size(path, ec);
                std::string display;
                if (multi) {
                    display = p;
                } else {
                    auto u8 = path.filename().u8string();
                    display.assign(u8.begin(), u8.end());
                }
                entries.push_back({path, ec ? 0 : size, display});
            }
        }

        if (entries.empty()) {
            if (any_failed) return 1;
            std::cout << "No text files found.\n";
            return 0;
        }

        const auto stats = Analyzer::analyze_files(entries, pool);

        // An unreadable file is reported on stderr and makes the exit
        // code non-zero, but doesn't hide the other files' results.
        std::vector<FileStats> ok_stats;
        ok_stats.reserve(stats.size());
        const bool several = stats.size() > 1;
        for (const auto& s : stats) {
            if (s.ok()) {
                print_stats(s);
                if (several) std::cout << "\n";
                ok_stats.push_back(s);
            } else {
                print_error(s);
                any_failed = true;
            }
        }
        if (ok_stats.size() > 1) print_aggregate(Analyzer::aggregate(ok_stats));
        std::cout.flush();

        if (show_time) {
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            uint64_t bytes = 0;
            for (const auto& s : ok_stats) bytes += s.total_bytes;
            std::cerr << "elapsed=" << std::fixed << std::setprecision(1) << secs * 1000.0 << " ms, "
                      << format_bytes(bytes) << " in " << ok_stats.size() << " file(s), "
                      << std::setprecision(2) << (secs > 0 ? bytes / secs / 1e9 : 0.0) << " GB/s, "
                      << pool.size() << " threads\n";
        }
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
    return any_failed ? 1 : 0;
}

