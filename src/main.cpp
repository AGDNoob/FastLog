// FastLog command line version.

#include "analyzer.hpp"
#include "cli/report.hpp"
#include "inspect/inspector.hpp"
#include "platform/platform.hpp"
#include "pool.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

using namespace fastlog;

constexpr const char* VERSION = "1.1.0";
constexpr const char* GITHUB_REPO = "AGDNoob/FastLog";

namespace {

void print_version() {
    std::cout << "FastLog v" << VERSION << "\n"
              << "Ultra High-Performance Log Analyzer\n"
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

void print_usage(std::ostream& os) {
    os << "FastLog v" << VERSION << " - Ultra High-Performance Log Analyzer\n\n"
       << "Usage:\n"
       << "  fastlog [options] <path>...    Analyze files and/or directories\n\n"
       << "  Directories are scanned recursively for text files. Without options,\n"
       << "  FastLog prints statistics plus error/warning counts for each file.\n\n"
       << "What to show:\n"
       << "  -e, --search TEXT    Lines containing TEXT (repeat for several: any of them)\n"
       << "  -x, --exclude TEXT   Leave out lines containing TEXT (repeatable)\n"
       << "  -E, --errors         Error lines: level ERROR/FATAL/CRITICAL/..., or, for lines\n"
       << "                       without a level, error keywords (exception, failed, ...)\n"
       << "  -W, --warnings       Warnings and errors\n"
       << "      --level LEVEL    Lines at LEVEL or worse: trace, debug, info, warn, error, fatal\n"
       << "      --all            Every line (with -x: every line except those)\n"
       << "  -s, --summary        Report: lines per level, keyword counts, the most frequent\n"
       << "                       errors/warnings (grouped), where in the file they are\n\n"
       << "  -e/--level/--errors combine: \"-E -e disk\" = error lines that mention disk.\n\n"
       << "Matching:\n"
       << "  -i, --ignore-case    Ignore case (default: \"smart case\" -- case-insensitive\n"
       << "                       unless TEXT contains capital letters)\n"
       << "  -S, --case-sensitive Match case exactly\n"
       << "  -w, --word           TEXT must be a whole word\n\n"
       << "Output:\n"
       << "  -c, --count          Only the number of matching lines per file\n"
       << "  -l, --files-with-matches  Only the names of files with matching lines\n"
       << "  -m, --max-count N    At most N matching lines per file\n"
       << "  -A N, -B N, -C N     N lines of context after / before / around each match\n"
       << "      --top N          Error groups shown by --summary (default 10)\n"
       << "      --json           JSON instead of text\n"
       << "      --color WHEN     auto (default), always, never\n\n"
       << "General:\n"
       << "      --flat           Don't descend into subdirectories\n"
       << "  -j, --threads N      Use N worker threads (default: all logical cores)\n"
       << "      --time           Print elapsed time and throughput to stderr\n"
       << "  -h, --help           Show this help\n"
       << "  -v, --version        Show version info\n"
       << "      --update         Check for updates\n"
       << "      --               Treat all following arguments as paths\n\n"
       << "Exit status: 0 = ok (with a line filter: something matched), 1 = nothing\n"
       << "matched / a file could not be read, 2 = usage error.\n";
}

// Upper bound on --threads: without one, `--threads 4000000000` tried to
// create billions of OS threads.
constexpr long kMaxThreads = 256;

bool parse_count(const std::string& value, uint64_t& out) {
    if (value.empty() || value.size() > 18) return false;
    uint64_t v = 0;
    for (char c : value) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint64_t>(c - '0');
    }
    out = v;
    return true;
}

bool parse_threads(const std::string& value, unsigned& out) {
    uint64_t v = 0;
    if (value.size() > 18) { // absurdly large: clamp, don't reject
        for (char c : value) {
            if (c < '0' || c > '9') return false;
        }
        out = kMaxThreads;
        return true;
    }
    if (!parse_count(value, v) || v == 0) return false;
    out = static_cast<unsigned>(std::min<uint64_t>(v, kMaxThreads));
    return true;
}

bool parse_level(std::string v, inspect::Level& out) {
    for (char& c : v) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    if (v == "trace" || v == "verbose") out = inspect::Level::Trace;
    else if (v == "debug") out = inspect::Level::Debug;
    else if (v == "info") out = inspect::Level::Info;
    else if (v == "warn" || v == "warning") out = inspect::Level::Warning;
    else if (v == "error" || v == "err") out = inspect::Level::Error;
    else if (v == "fatal" || v == "critical" || v == "crit") out = inspect::Level::Fatal;
    else return false;
    return true;
}

// Short flags without a value may be bundled: "-iw" = "-i -w".
constexpr const char* kBundleable = "EWsiSwclhv";

} // anonymous namespace

int main(int argc, char* argv[]) {
    platform::init_console();

    std::vector<std::string> args = platform::utf8_args(argc, argv);
    // Expand bundled short flags.
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--") break;
        if (a.size() > 2 && a[0] == '-' && a[1] != '-' &&
            a.find_first_not_of(kBundleable, 1) == std::string::npos) {
            std::vector<std::string> split;
            for (size_t k = 1; k < a.size(); ++k) split.push_back(std::string("-") + a[k]);
            args.erase(args.begin() + static_cast<long>(i));
            args.insert(args.begin() + static_cast<long>(i), split.begin(), split.end());
            i += split.size() - 1;
        }
    }

    bool recursive = true, show_time = false, summary = false, count = false, files_only = false;
    bool json = false, all_lines = false;
    enum class ColorWhen { Auto, Always, Never } color_when = ColorWhen::Auto;
    unsigned requested_threads = 0; // 0 = hardware_concurrency()
    uint64_t max_count = UINT64_MAX, top = 10, before = 0, after = 0;
    inspect::Options qopt;
    std::vector<std::string> paths;
    bool flags_done = false;

    // Value of an option given as "--opt VALUE", "--opt=VALUE" or "-o VALUE".
    auto value_of = [&](size_t& i, const std::string& name, std::string& out) -> bool {
        const std::string& a = args[i];
        if (a.size() > name.size() && a.compare(0, name.size(), name) == 0 && a[name.size()] == '=') {
            out = a.substr(name.size() + 1);
            return true;
        }
        if (i + 1 >= args.size()) return false;
        out = args[++i];
        return true;
    };
    auto is_opt = [](const std::string& a, const char* s, const char* l) {
        if (a == s || (l && a == l)) return true;
        return l && a.rfind(std::string(l) + "=", 0) == 0;
    };
    auto fail = [](const std::string& msg) {
        std::cerr << "Error: " << msg << " (see --help)\n";
        return 2;
    };

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (flags_done || a.empty() || a[0] != '-' || a == "-") {
            paths.push_back(a);
            continue;
        }
        std::string v;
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
        } else if (is_opt(a, "-j", "--threads")) {
            if (!value_of(i, a[1] == '-' ? "--threads" : "-j", v) || !parse_threads(v, requested_threads)) {
                return fail(std::string(a[1] == '-' ? "--threads" : "-j") + " expects a positive number");
            }
        } else if (is_opt(a, "-e", "--search")) {
            if (!value_of(i, "--search", v) || v.empty()) return fail("-e/--search expects a text");
            qopt.search.push_back(v);
        } else if (is_opt(a, "-x", "--exclude")) {
            if (!value_of(i, "--exclude", v) || v.empty()) return fail("-x/--exclude expects a text");
            qopt.exclude.push_back(v);
        } else if (a == "-E" || a == "--errors") {
            qopt.min_level = std::max(qopt.min_level, inspect::Level::Error);
        } else if (a == "-W" || a == "--warnings") {
            if (qopt.min_level == inspect::Level::None) qopt.min_level = inspect::Level::Warning;
        } else if (is_opt(a, "--level", "--level")) {
            if (!value_of(i, "--level", v) || !parse_level(v, qopt.min_level)) {
                return fail("--level expects trace, debug, info, warn, error or fatal");
            }
        } else if (a == "--all") {
            all_lines = true;
        } else if (a == "-s" || a == "--summary") {
            summary = true;
        } else if (a == "-i" || a == "--ignore-case") {
            qopt.case_mode = inspect::CaseMode::Insensitive;
        } else if (a == "-S" || a == "--case-sensitive") {
            qopt.case_mode = inspect::CaseMode::Sensitive;
        } else if (a == "-w" || a == "--word") {
            qopt.whole_word = true;
        } else if (a == "-c" || a == "--count") {
            count = true;
        } else if (a == "-l" || a == "--files-with-matches") {
            files_only = true;
        } else if (is_opt(a, "-m", "--max-count")) {
            if (!value_of(i, "--max-count", v) || !parse_count(v, max_count)) return fail("-m/--max-count expects a number");
        } else if (a == "-A" || a == "-B" || a == "-C" || a.rfind("--context=", 0) == 0 || a == "--context") {
            uint64_t n = 0;
            if (!value_of(i, "--context", v) || !parse_count(v, n) || n > 100000) return fail(a + " expects a number");
            if (a == "-A") after = n;
            else if (a == "-B") before = n;
            else before = after = n;
        } else if (is_opt(a, "--top", "--top")) {
            if (!value_of(i, "--top", v) || !parse_count(v, top) || top == 0) return fail("--top expects a positive number");
        } else if (a == "--json") {
            json = true;
        } else if (is_opt(a, "--color", "--color") || a == "--colour") {
            if (!value_of(i, "--color", v)) return fail("--color expects auto, always or never");
            if (v == "auto") color_when = ColorWhen::Auto;
            else if (v == "always") color_when = ColorWhen::Always;
            else if (v == "never") color_when = ColorWhen::Never;
            else return fail("--color expects auto, always or never");
        } else if (a == "--no-color") {
            color_when = ColorWhen::Never;
        } else {
            return fail("unknown option '" + a + "'");
        }
    }

    if (paths.empty()) {
        print_usage(std::cerr);
        return 1;
    }

    qopt.all_lines = all_lines;
    const bool selects = !qopt.search.empty() || qopt.min_level != inspect::Level::None || all_lines;
    if (!selects && !qopt.exclude.empty()) {
        return fail("-x/--exclude needs something to select: -e, --errors, --warnings, --level or --all");
    }
    if ((count || files_only) && !selects) return fail("-c/-l need -e, --errors, --warnings, --level or --all");
    if (summary && selects) return fail("--summary can't be combined with -e/--errors/--level; run them separately");

    cli::Config cfg;
    cfg.mode = count ? cli::Mode::Count
             : files_only ? cli::Mode::Files
             : summary ? cli::Mode::Summary
             : selects ? cli::Mode::Lines
             : cli::Mode::Stats;
    cfg.json = json;
    cfg.max_count = max_count;
    cfg.before = static_cast<unsigned>(before);
    cfg.after = static_cast<unsigned>(after);
    cfg.top = static_cast<size_t>(top);
    cfg.search = qopt.search;
    cfg.case_mode = qopt.case_mode;
    cfg.whole_word = qopt.whole_word;
    if (color_when == ColorWhen::Always) cfg.color = true;
    else if (color_when == ColorWhen::Auto) cfg.color = !json && !std::getenv("NO_COLOR") && platform::stdout_supports_color();

    qopt.max_stored = cfg.mode == cli::Mode::Lines ? max_count : 0;
    qopt.groups = cfg.mode == cli::Mode::Summary;
    const inspect::Query query(qopt);

    unsigned hw_threads = std::thread::hardware_concurrency();
    if (hw_threads == 0) hw_threads = 4;
    ThreadPool pool(requested_threads > 0 ? requested_threads : hw_threads);

    const auto t0 = std::chrono::steady_clock::now();
    bool any_failed = false;
    cli::Out out(stdout);

    try {
        // ---- Collect every file to analyze. With one path, names are
        // reported relative to it (or just the file name); with several,
        // they're prefixed with the path as given, so they stay unique.
        const bool multi = paths.size() > 1;
        std::vector<InputEntry> entries;
        bool any_directory = false;
        for (const std::string& p : paths) {
            const std::filesystem::path path = std::filesystem::u8path(p);
            std::error_code ec;
            const auto st = std::filesystem::status(path, ec);
            if (ec || !std::filesystem::exists(st)) {
                std::cerr << "Error: Path does not exist: " << p << "\n";
                any_failed = true;
                continue;
            }
            if (std::filesystem::is_directory(st)) {
                any_directory = true;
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
            if (any_failed) return selects ? 2 : 1;
            if (json) out << "{\"version\":\"" << VERSION << "\",\"files\":[],\"total\":{\"files\":0}}\n";
            else std::cout << "No text files found.\n";
            return selects ? 1 : 0;
        }
        cfg.multi_file = entries.size() > 1 || any_directory;

        const auto stats = Analyzer::analyze_files(entries, pool, &query);

        // An unreadable file is reported on stderr and makes the exit code
        // non-zero, but doesn't hide the other files' results.
        std::vector<FileStats> ok_stats;
        ok_stats.reserve(stats.size());
        uint64_t selected = 0;
        for (const auto& s : stats) {
            if (s.ok()) {
                ok_stats.push_back(s);
                selected += s.insights.selected;
            } else {
                std::cerr << "file=" << s.filename << "\nerror=" << s.error_message << "\n";
                any_failed = true;
            }
        }

        if (json) {
            cli::print_json(out, stats, cfg, VERSION);
        } else {
            const bool several = ok_stats.size() > 1;
            switch (cfg.mode) {
                case cli::Mode::Stats:
                    for (const auto& s : ok_stats) {
                        cli::print_stats(out, s);
                        if (several) out << "\n";
                    }
                    if (several) cli::print_aggregate(out, ok_stats);
                    break;
                case cli::Mode::Summary:
                    for (const auto& s : ok_stats) {
                        cli::print_summary(out, s, cfg);
                        if (several) out << "\n";
                    }
                    if (several) cli::print_summary_total(out, ok_stats);
                    break;
                case cli::Mode::Lines:
                    for (const auto& s : ok_stats) cli::print_lines(out, s, cfg);
                    break;
                case cli::Mode::Count:
                    for (const auto& s : ok_stats) {
                        if (cfg.multi_file) out << s.filename << ":";
                        out << std::to_string(s.insights.selected) << "\n";
                    }
                    break;
                case cli::Mode::Files:
                    for (const auto& s : ok_stats) {
                        if (s.insights.selected) out << s.filename << "\n";
                    }
                    break;
            }
        }
        out.flush();

        if (show_time) {
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            uint64_t bytes = 0;
            for (const auto& s : ok_stats) bytes += s.total_bytes;
            std::fprintf(stderr, "elapsed=%.1f ms, %s in %zu file(s), %.2f GB/s, %u threads\n", secs * 1000.0,
                         cli::format_bytes(bytes).c_str(), ok_stats.size(), secs > 0 ? bytes / secs / 1e9 : 0.0,
                         pool.size());
        }
        if (selects) return any_failed ? 2 : (selected ? 0 : 1);
    } catch (const std::exception& e) {
        out.flush();
        std::cerr << "Error: " << e.what() << "\n";
        return 2;
    }
    return any_failed ? 1 : 0;
}
