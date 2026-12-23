
#include "analyzer.hpp"
#include "cli/follow.hpp"
#include "cli/glob.hpp"
#include "cli/options.hpp"
#include "cli/remote.hpp"
#include "cli/serve.hpp"
#include "cli/report.hpp"
#include "inspect/inspector.hpp"
#include "io/source.hpp"
#include "io/ssh.hpp"
#include "platform/platform.hpp"
#include "pool.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace fastlog;

constexpr const char* VERSION = "1.2.1";
constexpr const char* GITHUB_REPO = "AGDNoob/FastLog";

namespace {

void print_version() {
    std::cout << "FastLog " << VERSION << "\n"
              << "https://github.com/" << GITHUB_REPO << "\n";
}

// "1.10.2" -> {1,10,2}, "-beta" etc ignored
std::vector<unsigned> version_numbers(const std::string& v) {
    std::vector<unsigned> out;
    unsigned cur = 0;
    bool digits = false;
    for (char c : v) {
        if (c >= '0' && c <= '9') {
            cur = cur * 10 + static_cast<unsigned>(c - '0');
            digits = true;
        } else if (c == '.' && digits) {
            out.push_back(cur);
            cur = 0;
            digits = false;
        } else {
            break;
        }
    }
    if (digits) out.push_back(cur);
    while (!out.empty() && out.back() == 0) out.pop_back(); // 1.2 == 1.2.0
    return out;
}

int check_update() {
    std::cout << "Looking up the latest release on github.com/" << GITHUB_REPO << " ...\n";
    std::string latest, error;
    if (!platform::fetch_latest_version(GITHUB_REPO, latest, error)) {
        std::cerr << "Could not find out: " << error << ".\n"
                  << "Releases: https://github.com/" << GITHUB_REPO << "/releases\n";
        return 1;
    }
    const auto have = version_numbers(VERSION), got = version_numbers(latest);
    if (got > have) {
        std::cout << "Version " << latest << " is available (this is " << VERSION << ").\n"
                  << "Download: https://github.com/" << GITHUB_REPO << "/releases/latest\n";
    } else if (got == have) {
        std::cout << "This is the latest version (" << VERSION << ").\n";
    } else {
        std::cout << "This version (" << VERSION << ") is newer than the latest release (" << latest << ").\n";
    }
    return 0;
}

void print_usage(std::ostream& os) {
    os << "FastLog " << VERSION << " - log file analyzer\n\n"
       << "Usage:\n"
       << "  fastlog [options] <path>...\n\n"
       << "  Paths are files or folders (searched recursively for text files, .gz\n"
       << "  included), - for standard input (also used when no path is given and\n"
       << "  input is piped in), or files on other machines:\n"
       << "    https://server/logs/app.log    ftp://user@server/logs/app.log\n"
       << "    sftp://user@server/var/log/app.log   (needs only SFTP, no shell)\n"
       << "    ssh://user@server/var/log/app.log    (analyzed on the server itself)\n"
       << "  Without options, FastLog prints statistics and the number of errors and\n"
       << "  warnings for each file.\n\n"
       << "Selecting lines (several criteria: a line must meet all of them):\n"
       << "  -e, --search TEXT    Lines containing TEXT (repeat: any of them)\n"
       << "  -r, --regex RE       Lines matching the regular expression RE (repeat: any)\n"
       << "  -a, --and TEXT       Lines that also contain TEXT (repeat: all of them)\n"
       << "  -x, --exclude TEXT   Leave out lines containing TEXT (repeatable)\n"
       << "      --where COND     Field condition, e.g. status>=500, user=alice,\n"
       << "                       msg~timeout, latency_ms>250, trace_id (field present).\n"
       << "                       Fields are key=value, key: value or JSON. Repeatable.\n"
       << "  -E, --errors         Errors: level ERROR/FATAL/CRITICAL/..., or, without a\n"
       << "                       level, error keywords (exception, failed, ...)\n"
       << "  -W, --warnings       Warnings and errors\n"
       << "      --level LEVEL    LEVEL or worse: trace, debug, info, warn, error, fatal\n"
       << "      --since TIME     Only lines from TIME on, by their timestamp\n"
       << "      --until TIME     Only lines up to TIME. TIME: 2026-12-07, \"2026-12-07 14:30\",\n"
       << "                       14:30 (today), -30m / -2h / -1d (before now)\n"
       << "      --all            Every line\n\n"
       << "  Lines of a stack trace or other multi-line entry count as part of the\n"
       << "  entry: with --errors they are printed with it.\n\n"
       << "Matching:\n"
       << "  -i, --ignore-case    Ignore case (default: ignore case unless TEXT has capitals)\n"
       << "  -S, --case-sensitive Match case exactly\n"
       << "  -w, --word           TEXT must be a whole word\n\n"
       << "Output:\n"
       << "  -c, --count          Only the number of selected lines per file\n"
       << "  -l, --files-with-matches  Only the names of files with selected lines\n"
       << "  -o, --only-matching  Only the matching parts of each line\n"
       << "  -m, --max-count N    At most N lines per file\n"
       << "  -A N, -B N, -C N     N lines of context after / before / around each line\n"
       << "      --merge          Lines of all files in one list, ordered by time\n"
       << "  -s, --summary        Report: entries per level, keywords, the most frequent\n"
       << "                       errors and warnings (grouped), when they happened\n"
       << "      --top N          Groups shown by --summary (default 10)\n"
       << "      --save-baseline FILE  Store the error/warning groups in FILE\n"
       << "      --baseline FILE  Compare with a stored baseline: mark groups that are new\n"
       << "      --json           JSON instead of text\n"
       << "      --color WHEN     auto (default), always, never\n"
       << "      --no-multiline   Treat every line on its own (no stack trace grouping)\n\n"
       << "Following a growing log:\n"
       << "  -f, --follow         Print the last selected lines, then new ones as they are\n"
       << "                       written (Ctrl+C to stop). Without a filter: every line.\n"
       << "      --tail N         How many lines to print first (default 10)\n\n"
       << "Files on other machines (http, https, ftp, ftps, sftp):\n"
       << "      --user NAME      User name (instead of user@ in the URL)\n"
       << "      --interval SECS  With -f: how often to look for new lines (default 2)\n"
       << "  A password is asked for when needed (or taken from FASTLOG_PASSWORD; FTP and\n"
       << "  HTTP also read ~/.netrc, SFTP uses your SSH keys). Only new bytes are\n"
       << "  transferred when following. Uses curl and the OpenSSH sftp client.\n"
       << "  ssh:// runs the same command on the server (Linux, x86-64): FastLog copies\n"
       << "  its program there once (~/.cache/fastlog, checked by SHA-256) and only the\n"
       << "  results come back. The server's disk space is checked first.\n"
       << "      --remove-agent ssh://user@server   Remove that program from the server\n\n"
       << "Files:\n"
       << "      --glob PATTERN   Only files in folders whose name matches PATTERN (* ? [a-z]\n"
       << "                       **); !PATTERN leaves them out. Repeatable.\n"
       << "      --flat           Don't descend into subfolders\n\n"
       << "General:\n"
       << "  -j, --threads N      Worker threads (default: all logical cores)\n"
       << "      --time           Print the elapsed time and throughput to stderr\n"
       << "  -h, --help           Show this help\n"
       << "  -v, --version        Show the version\n"
       << "      --update         Check whether a newer version has been released\n"
       << "      --               Treat all following arguments as paths\n\n"
       << "Exit status: 0 = ok (when selecting lines: some were found), 1 = nothing\n"
       << "found, or (statistics, summary) a file could not be read, 2 = invalid\n"
       << "arguments, or (when selecting lines) a file could not be read.\n";
}

// without a cap --threads 4000000000 tried to spawn billions of threads. lol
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
    if (value.size() > 18) { // silly big: clamp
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

struct GlobFilter {
    std::vector<std::string> include, exclude;
    bool empty() const { return include.empty() && exclude.empty(); }
    bool accepts(const std::string& rel) const {
        for (const auto& p : exclude) {
            if (cli::glob_matches_path(p, rel)) return false;
        }
        if (include.empty()) return true;
        for (const auto& p : include) {
            if (cli::glob_matches_path(p, rel)) return true;
        }
        return false;
    }
};

bool read_baseline(const std::string& path, std::unordered_set<std::string>& out) {
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line[0] != '#') out.insert(line);
    }
    return true;
}

bool write_baseline(const std::string& path, const std::vector<FileStats>& files) {
    std::set<std::string> patterns;
    for (const auto& s : files) {
        for (const auto& g : s.insights.groups) patterns.insert(g.pattern);
    }
    std::ofstream o(std::filesystem::u8path(path), std::ios::binary | std::ios::trunc);
    if (!o) return false;
    o << "# FastLog baseline: one error/warning pattern per line (numbers replaced by #)\n";
    for (const auto& p : patterns) o << p << "\n";
    return static_cast<bool>(o);
}

// "-iw" = "-i -w"
constexpr const char* kBundleable = "EWsiSwclhvnof";
constexpr const char* kWithValue = "eraxmjABC";

} // anonymous namespace

int main(int argc, char* argv[]) {
    platform::init_console();

    std::vector<std::string> args = platform::utf8_args(argc, argv);
    // ssh calling us as askpass
    if (io::askpass_requested()) return io::askpass_main(args, true);
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (a == "--") break;
        if (cli::takes_value(a)) { // whatever comes next is the value, even "-foo"
            ++i;
            continue;
        }
        // "-C3" = "-C 3"
        if (a.size() > 2 && a[0] == '-' && std::strchr(kWithValue, a[1])) {
            const std::string opt = a.substr(0, 2), val = a.substr(2);
            args[i] = opt;
            args.insert(args.begin() + static_cast<long>(i) + 1, val);
            ++i;
            continue;
        }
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
    bool json = false, all_lines = false, only_matching = false, merge = false, follow = false;
    bool no_multiline = false;
    bool agent = false; // on a server (cli/remote.hpp)
    bool serve = false; // for the GUI (cli/serve.hpp)
    enum class ColorWhen { Auto, Always, Never } color_when = ColorWhen::Auto;
    unsigned requested_threads = 0; // 0 = hw concurrency
    uint64_t max_count = UINT64_MAX, top = 10, before = 0, after = 0, tail = 10;
    std::string since_text, until_text, baseline_in, baseline_out, remote_user, remove_from;
    uint64_t interval = 2; // -f on remote files
    bool implicit_stdin = false;
    GlobFilter globs;
    inspect::Options qopt;
    std::vector<std::string> paths;
    bool flags_done = false;

    // --opt VALUE, --opt=VALUE, -o VALUE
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
            return check_update();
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
        } else if (is_opt(a, "-r", "--regex")) {
            if (!value_of(i, "--regex", v) || v.empty()) return fail("-r/--regex expects a regular expression");
            qopt.regex.push_back(v);
        } else if (is_opt(a, "-a", "--and")) {
            if (!value_of(i, "--and", v) || v.empty()) return fail("-a/--and expects a text");
            qopt.all_of.push_back(v);
        } else if (is_opt(a, "-x", "--exclude")) {
            if (!value_of(i, "--exclude", v) || v.empty()) return fail("-x/--exclude expects a text");
            qopt.exclude.push_back(v);
        } else if (is_opt(a, "--where", "--where")) {
            inspect::FieldCond c;
            std::string err;
            if (!value_of(i, "--where", v)) return fail("--where expects a condition like status>=500");
            if (!inspect::parse_field_cond(v, c, err)) return fail("--where " + v + ": " + err);
            qopt.where.push_back(std::move(c));
        } else if (a == "-E" || a == "--errors") {
            qopt.min_level = std::max(qopt.min_level, inspect::Level::Error);
        } else if (a == "-W" || a == "--warnings") {
            if (qopt.min_level == inspect::Level::None) qopt.min_level = inspect::Level::Warning;
        } else if (is_opt(a, "--level", "--level")) {
            if (!value_of(i, "--level", v) || !parse_level(v, qopt.min_level)) {
                return fail("--level expects trace, debug, info, warn, error or fatal");
            }
        } else if (is_opt(a, "--since", "--since")) {
            if (!value_of(i, "--since", since_text)) return fail("--since expects a time");
        } else if (is_opt(a, "--until", "--until")) {
            if (!value_of(i, "--until", until_text)) return fail("--until expects a time");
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
        } else if (a == "-o" || a == "--only-matching") {
            only_matching = true;
        } else if (a == "-n" || a == "--line-number") {
            // always on anyway, accepted because of grep muscle memory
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
        } else if (a == "--merge") {
            merge = true;
        } else if (a == "-f" || a == "--follow") {
            follow = true;
        } else if (is_opt(a, "--tail", "--tail")) {
            if (!value_of(i, "--tail", v) || !parse_count(v, tail)) return fail("--tail expects a number");
        } else if (is_opt(a, "--remove-agent", "--remove-agent")) {
            if (!value_of(i, "--remove-agent", remove_from) || !io::is_ssh_url(remove_from)) {
                return fail("--remove-agent expects ssh://user@server");
            }
        } else if (is_opt(a, "--user", "--user")) {
            if (!value_of(i, "--user", remote_user) || remote_user.empty()) return fail("--user expects a name");
        } else if (is_opt(a, "--interval", "--interval")) {
            if (!value_of(i, "--interval", v) || !parse_count(v, interval) || interval == 0 || interval > 3600) {
                return fail("--interval expects seconds (1 to 3600)");
            }
        } else if (is_opt(a, "--glob", "--glob")) {
            if (!value_of(i, "--glob", v) || v.empty() || v == "!") return fail("--glob expects a pattern");
            if (v[0] == '!') globs.exclude.push_back(v.substr(1));
            else globs.include.push_back(v);
        } else if (is_opt(a, "--baseline", "--baseline")) {
            if (!value_of(i, "--baseline", baseline_in) || baseline_in.empty()) return fail("--baseline expects a file");
        } else if (is_opt(a, "--save-baseline", "--save-baseline")) {
            if (!value_of(i, "--save-baseline", baseline_out) || baseline_out.empty()) {
                return fail("--save-baseline expects a file");
            }
        } else if (a == "--no-multiline") {
            no_multiline = true;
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
        } else if (a == "--agent") {
            agent = true;
        } else if (a == "--serve") {
            serve = true;
        } else {
            return fail("unknown option '" + a + "'");
        }
    }

    if (!remove_from.empty()) return cli::remove_agent_main(remove_from, remote_user);

    // ssh:// -> run the whole thing on the server
    for (const std::string& p : paths) {
        if (!io::is_ssh_url(p)) continue;
        if (agent) return fail("ssh:// paths can't be used on the server itself");
        const bool color = color_when == ColorWhen::Always ||
                           (color_when == ColorWhen::Auto && !json && !std::getenv("NO_COLOR") &&
                            platform::stdout_supports_color());
        return cli::run_on_server(args, remote_user, color);
    }
    if (agent) {
        if (requested_threads == 0) requested_threads = std::max(1u, std::thread::hardware_concurrency() / 2);
        if (serve) return cli::serve_main(requested_threads);
        cli::agent_mode_started();
    } else if (serve) {
        return fail("--serve is started by the FastLog window on a server");
    }

    if (paths.empty()) {
        if (!platform::stdin_is_terminal()) {
            paths.push_back("-");
            implicit_stdin = true;
        } else {
            print_usage(std::cerr);
            return 1;
        }
    }

    // time range
    const int64_t now = inspect::local_now_ms();
    if (!since_text.empty()) {
        qopt.since = inspect::parse_user_time(since_text, now, false);
        if (qopt.since == inspect::kNoTime) return fail("--since: can't read '" + since_text + "' as a time");
    }
    if (!until_text.empty()) {
        qopt.until = inspect::parse_user_time(until_text, now, true);
        if (qopt.until == inspect::kNoTime) return fail("--until: can't read '" + until_text + "' as a time");
    }
    if (qopt.since != inspect::kNoTime && qopt.until != inspect::kNoTime && qopt.since > qopt.until) {
        return fail("--since is later than --until");
    }

    const bool text_criteria =
        !qopt.search.empty() || !qopt.regex.empty() || !qopt.all_of.empty() || !qopt.where.empty();
    const bool time_filter = qopt.since != inspect::kNoTime || qopt.until != inspect::kNoTime;
    bool selects = text_criteria || qopt.min_level != inspect::Level::None || all_lines || time_filter;
    if (!baseline_in.empty() || !baseline_out.empty()) summary = true;

    if (follow) {
        if (count || files_only || summary || json || merge) {
            return fail("-f/--follow prints lines; it can't be combined with -c, -l, --summary, --json or --merge");
        }
        if (!selects) all_lines = selects = true; // like tail -f
    }
    if (!selects && !qopt.exclude.empty()) {
        return fail("-x/--exclude needs something to select: -e, -r, -a, --where, --errors, --level, --since or --all");
    }
    if ((count || files_only) && !selects) {
        return fail("-c/-l need something to select: -e, -r, -a, --where, --errors, --level, --since or --all");
    }
    if (summary && selects) {
        return fail("--summary (and --baseline) can't be combined with line filters; run them separately");
    }
    if (only_matching && !text_criteria) return fail("-o needs -e, -r, -a or --where: something to print");
    if (only_matching && (before || after)) return fail("-o can't be combined with context lines (-A/-B/-C)");
    if (merge && (before || after)) return fail("--merge can't be combined with context lines (-A/-B/-C)");
    if (merge && (count || files_only || summary || !selects)) {
        return fail("--merge needs a line filter and can't be combined with -c, -l or --summary");
    }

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
    cfg.only_matching = only_matching;
    if (color_when == ColorWhen::Always) cfg.color = true;
    else if (color_when == ColorWhen::Auto) cfg.color = !json && !std::getenv("NO_COLOR") && platform::stdout_supports_color();
    if (!baseline_in.empty()) {
        if (!read_baseline(baseline_in, cfg.baseline)) {
            std::cerr << "Error: can't read the baseline " << baseline_in << "\n";
            return 2;
        }
        cfg.have_baseline = true;
    }

    qopt.all_lines = all_lines;
    qopt.max_stored = cfg.mode == cli::Mode::Lines ? max_count : 0;
    qopt.groups = cfg.mode == cli::Mode::Summary;
    qopt.multiline = !no_multiline;
    // per-line level counting is only for stats/summary, search skips it (way faster)
    qopt.line_stats = cfg.mode == cli::Mode::Stats || cfg.mode == cli::Mode::Summary;
    qopt.timeline = cfg.mode == cli::Mode::Summary;
    qopt.match_times = merge || (json && cfg.mode == cli::Mode::Lines);
    const inspect::Query query(qopt);
    if (!query.error().empty()) return fail(query.error());
    cfg.query = &query;
    const bool byte_stats = cfg.mode == cli::Mode::Stats || cfg.mode == cli::Mode::Summary;

    unsigned hw_threads = std::thread::hardware_concurrency();
    if (hw_threads == 0) hw_threads = 4;
    ThreadPool pool(requested_threads > 0 ? requested_threads : hw_threads);

    const auto t0 = std::chrono::steady_clock::now();
    bool any_failed = false;
    std::vector<std::shared_ptr<io::Source>> sources; // temp copies, removed at the end
    cli::Out out(stdout);

    try {
        // one path: names relative to it. several: prefixed so they stay unique
        const bool multi = paths.size() > 1;
        std::vector<InputEntry> entries;
        bool any_directory = false;
        for (const std::string& p : paths) {
            if (io::is_source(p)) {
                // stdin/remote -> temp copy first (kept updated with -f)
                std::string err;
                auto src = io::Source::open(p, err);
                if (!src) {
                    std::cerr << "Error: " << err << "\n";
                    any_failed = true;
                    continue;
                }
                if (!remote_user.empty() && src->kind() != io::Source::Kind::Stdin) src->set_user(remote_user);
                if (src->kind() != io::Source::Kind::Stdin && !src->user().empty() && src->lacks_password()) {
                    const char* env_pw = std::getenv("FASTLOG_PASSWORD");
                    std::string pw;
                    if (env_pw && *env_pw) {
                        src->set_password(env_pw);
                    } else if (src->kind() == io::Source::Kind::Curl) {
                        // sftp asks by itself if it needs one, keys might be enough
                        if (platform::read_password("Password for " + src->user() + "@" + src->host() + ": ", pw)) {
                            src->set_password(pw);
                        }
                    }
                }
                std::vector<std::shared_ptr<io::Source>> parts;
                if (src->is_listing()) {
                    const std::vector<std::string> names = src->list(err);
                    if (names.empty()) {
                        std::cerr << "Error: " << err << "\n";
                        any_failed = true;
                        continue;
                    }
                    any_directory = true;
                    for (const std::string& name : names) {
                        if (!globs.empty() && !globs.accepts(name)) continue;
                        auto e = src->open_entry(name, err);
                        if (!e) {
                            std::cerr << "Error: " << err << "\n";
                            any_failed = true;
                            continue;
                        }
                        parts.push_back(std::move(e));
                    }
                } else {
                    parts.push_back(src);
                }
                for (auto& part : parts) {
                    platform::catch_interrupt(); // ctrl+c: stop the transfer, clean up the temp file
                    const bool show = platform::stderr_is_terminal() && part->kind() != io::Source::Kind::Stdin;
                    const auto t_start = std::chrono::steady_clock::now();
                    bool shown = false;
                    auto progress = [&](uint64_t n) {
                        if (!show || std::chrono::steady_clock::now() - t_start < std::chrono::seconds(1)) return;
                        std::fprintf(stderr, "\r%s: %s received   ", part->name().c_str(), cli::format_bytes(n).c_str());
                        shown = true;
                    };
                    // whatever is there in the first moment counts as old (--tail), rest is new
                    const bool ok = part->fetch(err, progress, follow && part->kind() == io::Source::Kind::Stdin ? 300 : 0);
                    if (shown) std::fprintf(stderr, "\r%60s\r", "");
                    if (platform::interrupted()) return 130;
                    if (!ok) {
                        std::cerr << "Error: " << err << "\n";
                        any_failed = true;
                        continue;
                    }
                    if (implicit_stdin && part->size() == 0 && part->ended()) {
                        print_usage(std::cerr); // nothing piped in
                        return 1;
                    }
                    entries.push_back({part->local_path(), part->size(), multi ? part->display() : part->name()});
                    sources.push_back(std::move(part));
                }
                continue;
            }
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
                auto listed = Analyzer::list_directory(path, recursive, "");
                for (auto& e : listed) {
                    if (!globs.empty() && !globs.accepts(e.display)) continue;
                    e.display = prefix + e.display;
                    entries.push_back(std::move(e));
                }
            } else {
                // named files are always analyzed, whatever the extension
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

        if (follow) {
            for (const auto& e : entries) {
                std::error_code ec;
                if (std::filesystem::is_regular_file(e.path, ec)) {
                    unsigned char magic[2] = {0, 0};
                    std::ifstream in(e.path, std::ios::binary);
                    in.read(reinterpret_cast<char*>(magic), 2);
                    if (magic[0] == 0x1f && magic[1] == 0x8b) {
                        return fail("-f/--follow can't follow a compressed (.gz) file: " + e.display);
                    }
                }
            }
            out.flush();
            for (auto& s : sources) s->start_live(static_cast<unsigned>(interval * 1000));
            platform::catch_interrupt();
            std::vector<std::string> shown_errors(sources.size());
            auto tick = [&] {
                for (size_t k = 0; k < sources.size(); ++k) {
                    const std::string e = sources[k]->last_error();
                    if (e != shown_errors[k]) {
                        if (!e.empty()) std::fprintf(stderr, "%s: %s; still trying\n", sources[k]->name().c_str(), e.c_str());
                        else std::fprintf(stderr, "%s: reachable again\n", sources[k]->name().c_str());
                        shown_errors[k] = e;
                    }
                }
                // only stdin can end
                return entries.size() == 1 && sources.size() == 1 &&
                       sources[0]->kind() == io::Source::Kind::Stdin && sources[0]->ended();
            };
            return cli::follow(entries, query, cfg, tail, tick);
        }

        auto report_error = [&](const FileStats& s) {
            out.flush();
            std::cerr << "file=" << s.filename << "\nerror=" << s.error_message << "\n";
            any_failed = true;
        };
        auto print_time = [&](uint64_t bytes, size_t files) {
            if (!show_time) return;
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            std::fprintf(stderr, "elapsed=%.1f ms, %s in %zu file(s), %.2f GB/s, %u threads\n", secs * 1000.0,
                         cli::format_bytes(bytes).c_str(), files, secs > 0 ? bytes / secs / 1e9 : 0.0, pool.size());
        };

        if (cfg.mode == cli::Mode::Lines && !json && !merge) {
            // print while analyzing instead of collecting, keeps memory flat no matter how
            // many lines match
            constexpr uint64_t kLargeFile = 4ull * 1024 * 1024;
            constexpr uint64_t kBatchBytes = 64ull * 1024 * 1024;
            constexpr size_t kBatchFiles = 256;
            uint64_t selected = 0, bytes = 0;
            size_t ok_files = 0;
            for (size_t i = 0; i < entries.size();) {
                if (entries[i].size >= kLargeFile) {
                    cli::LinePrinter printer(out, cfg, entries[i].display);
                    AnalyzeOptions o;
                    o.query = &query;
                    o.byte_stats = byte_stats;
                    o.sink = &printer;
                    FileStats s = Analyzer::analyze_file(entries[i].path, pool, o);
                    printer.finish();
                    s.filename = entries[i].display;
                    if (s.ok()) {
                        selected += s.insights.selected;
                        bytes += s.total_bytes;
                        ++ok_files;
                    } else {
                        report_error(s);
                    }
                    ++i;
                    continue;
                }
                size_t j = i;
                uint64_t batch_bytes = 0;
                while (j < entries.size() && entries[j].size < kLargeFile && j - i < kBatchFiles &&
                       batch_bytes < kBatchBytes) {
                    batch_bytes += entries[j].size;
                    ++j;
                }
                const std::vector<InputEntry> batch(entries.begin() + static_cast<long>(i),
                                                    entries.begin() + static_cast<long>(j));
                const auto res = Analyzer::analyze_files(batch, pool, &query, byte_stats);
                for (const auto& s : res) {
                    if (!s.ok()) {
                        report_error(s);
                        continue;
                    }
                    cli::print_lines(out, s, cfg);
                    selected += s.insights.selected;
                    bytes += s.total_bytes;
                    ++ok_files;
                }
                i = j;
            }
            out.flush();
            print_time(bytes, ok_files);
            return any_failed ? 2 : (selected ? 0 : 1);
        }

        auto stats = Analyzer::analyze_files(entries, pool, &query, byte_stats);

        // unreadable file -> stderr + nonzero exit, but the rest still prints
        uint64_t selected = 0;
        for (const auto& s : stats) {
            if (s.ok()) selected += s.insights.selected;
            else report_error(s);
        }
        if (json) cli::print_json(out, stats, cfg, VERSION);
        std::vector<FileStats> ok_stats; // can be millions of lines, don't copy
        ok_stats.reserve(stats.size());
        for (auto& s : stats) {
            if (s.ok()) ok_stats.push_back(std::move(s));
        }
        stats.clear();

        if (!json) {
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
                    if (merge) {
                        cli::print_merged(out, ok_stats, cfg);
                    } else {
                        for (const auto& s : ok_stats) cli::print_lines(out, s, cfg);
                    }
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

        if (!baseline_out.empty()) {
            if (!write_baseline(baseline_out, ok_stats)) {
                std::cerr << "Error: can't write the baseline " << baseline_out << "\n";
                any_failed = true;
            } else {
                std::cerr << "Baseline saved to " << baseline_out << "\n";
            }
        }

        {
            uint64_t bytes = 0;
            for (const auto& s : ok_stats) bytes += s.total_bytes;
            print_time(bytes, ok_stats.size());
        }
        if (selects) return any_failed ? 2 : (selected ? 0 : 1);
    } catch (const std::exception& e) {
        out.flush();
        std::cerr << "Error: " << e.what() << "\n";
        return 2;
    }
    return any_failed ? 1 : 0;
}
