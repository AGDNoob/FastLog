// Tests for the search features: regular expressions (against std::regex as
// the reference), timestamps, field conditions, file name patterns, gzip,
// multi-line entries, the fast search path (must select exactly what the
// full analysis selects) and the SIMD newline count.
//
// Usage: fastlog_feature_tests <tests/fixtures directory>

#include "analyzer.hpp"
#include "cli/glob.hpp"
#include "inspect/inspector.hpp"
#include "inspect/textscan.hpp"
#include "io/gzip.hpp"
#include "platform/platform.hpp"
#include "pool.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

using namespace fastlog;
using namespace fastlog::inspect;
namespace fs = std::filesystem;

namespace {

int g_checks = 0, g_failures = 0;

void check(bool cond, const std::string& what) {
    ++g_checks;
    if (!cond) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

template <class A, class B>
void check_eq(const A& a, const B& b, const std::string& what) {
    ++g_checks;
    if (!(a == b)) {
        ++g_failures;
        std::ostringstream os;
        os << what << " (got " << a << ", expected " << b << ")";
        std::fprintf(stderr, "FAIL: %s\n", os.str().c_str());
    }
}

Result inspect_text(const std::string& text, const Options& o) {
    Query q(o);
    ChunkInspector ci(q, text.size());
    ci.feed(text.data(), text.size(), 0);
    ci.finish();
    return ChunkInspector::merge({std::move(ci.result())}, UINT64_MAX, 1000);
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream os;
    os << in.rdbuf();
    return os.str();
}

// ---------------------------------------------------------------------------
// Regular expressions
// ---------------------------------------------------------------------------

bool re_matches(const std::string& pattern, const std::string& line, bool icase) {
    Regex re;
    std::string err;
    if (!re.compile(pattern, icase, err)) {
        check(false, "regex compiles: " + pattern + " (" + err + ")");
        return false;
    }
    RegexSearcher s(re);
    return s.matches(line.data(), line.size());
}

void test_regex_against_std() {
    const char* const patterns[] = {
        "disk",        "d.sk",          "err(or)?",       "[0-9]+ms",     "^INFO",        "full$",
        "\\bdisk\\b",  "a|b|c",         "(foo|bar)+baz",  "x{2,3}",       "[^a-z ]{3}",   "\\d{3}-\\d",
        "user=\\w+",   "\\s{2,}",       "timeout|reset",  "^$",           "(?:ab)*c",     "[[:digit:]]+x",
        "blk_-?\\d+",  "\\Berr",        "^\\w+=\\d+$",    "a.c|x.z",      "[a-c]{2}[0-9]", "(a|ab)(c|bcd)",
        "e\\.g\\.",    "[-_=]{2}",      "INFO.*disk",     "^.{5}$",       "\\D\\d\\D",    "foo|",
    };
    static const char* const words[] = {"disk", "Disk", "INFO", "error", "err", "full", "user=bob", "123-4",
                                        "foo", "bar", "baz", "xx", "xxx", "ab", "abc", "c", "blk_-12",
                                        "e.g.", "--", "__", "timeout", "reset", "abcd", "x1z", "5ms"};
    std::mt19937 rng(4242);
    std::vector<std::string> lines = {"", "INFO", "disk full", "a=1", "  ", "foobarbaz", "abbcd"};
    for (int i = 0; i < 400; ++i) {
        std::string l;
        const int n = static_cast<int>(rng() % 6);
        for (int k = 0; k < n; ++k) {
            if (k) l += (rng() % 5 == 0) ? "  " : " ";
            l += words[rng() % (sizeof(words) / sizeof(words[0]))];
        }
        if (rng() % 7 == 0) l += std::to_string(rng() % 1000);
        lines.push_back(l);
    }
    for (const char* p : patterns) {
        for (bool icase : {false, true}) {
            std::regex ref(p, icase ? std::regex::ECMAScript | std::regex::icase : std::regex::ECMAScript);
            int wrong = 0;
            for (const std::string& l : lines) {
                const bool want = std::regex_search(l, ref);
                if (re_matches(p, l, icase) != want && ++wrong <= 3) {
                    check(false, std::string("regex '") + p + "' on '" + l + "'" + (icase ? " (icase)" : "") +
                                     " should " + (want ? "" : "not ") + "match");
                }
            }
            check(wrong == 0, std::string("regex '") + p + "' agrees with std::regex");
        }
    }
}

void test_regex_details() {
    Regex re;
    std::string err;
    check(!re.compile("(abc", false, err), "unbalanced ( is an error");
    check(!re.compile("[a-", false, err), "unclosed class is an error");
    check(!re.compile("a{3,1}", false, err), "bad repeat is an error");

    // leftmost-longest find
    auto find = [](const char* pat, const std::string& s, size_t from, size_t& b, size_t& e) {
        Regex r;
        std::string er;
        r.compile(pat, false, er);
        RegexSearcher rs(r);
        return rs.find(s.data(), s.size(), from, &b, &e);
    };
    size_t b = 0, e = 0;
    check(find("a+", "xaaay", 0, b, e) && b == 1 && e == 4, "find a+ in xaaay = [1,4)");
    check(find("ab|abcd", "abcd", 0, b, e) && b == 0 && e == 4, "leftmost-longest picks abcd");
    check(find("\\d+", "id 12 and 345", 5, b, e) && b == 10 && e == 13, "find from an offset");
    check(!find("z", "abc", 0, b, e), "no match");

    // prefix start: overlapping occurrences of the prefix
    check(re_matches("aaab", "aaaab", false), "prefix search handles overlapping prefixes");
    check(re_matches("(?i)blk_\\d+", "xx BLK_123", false), "case-insensitive prefix");
    check(!re_matches("blk_\\d+", "blk_x blk_", false), "prefix present but no match");
    Regex p;
    p.compile("blk_-?\\d+", false, err);
    check_eq(p.prefix(), std::string("blk_"), "prefix of blk_-?\\d+");
    p.compile("(?i)Error: \\w+", false, err);
    check_eq(p.prefix(), std::string("ERROR: "), "case-insensitive prefix is stored upper-cased");
    check(!p.prefix_case_sensitive(), "... and marked so");
    p.compile("a|b", false, err);
    check(p.prefix().empty(), "no prefix for an alternation");

    // UTF-8: '.' is one character
    check(re_matches("^caf.$", "caf\xC3\xA9", false), ". matches a 2-byte character");
    check(re_matches("\xC3\xA4+", "x\xC3\xA4\xC3\xA4y", false), "repeat of a multi-byte character");
}

// ---------------------------------------------------------------------------
// Timestamps
// ---------------------------------------------------------------------------

int64_t at(int y, int mo, int d, int h, int mi, int s, int ms = 0) {
    return days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d)) * 86400000 + h * 3600000LL +
           mi * 60000LL + s * 1000LL + ms;
}

void test_timestamps() {
    struct Case {
        const char* line;
        int64_t want;
    };
    const Case cases[] = {
        {"2026-12-07T10:15:30.123Z started", at(2026, 12, 7, 10, 15, 30, 123)},
        {"2026-12-07 10:15:30,123 +0100 INFO x", at(2026, 12, 7, 10, 15, 30, 123)},
        {"2026/12/07 10:15:30 x", at(2026, 12, 7, 10, 15, 30)},
        {"10.0.0.1 - - [07/Dec/2026:10:15:30 +0100] \"GET / HTTP/1.1\" 200", at(2026, 12, 7, 10, 15, 30)},
        {"Dec  7 10:15:30 host sshd[1]: x", at(2026, 12, 7, 10, 15, 30)},
        {"07.12.2026 10:15:30 x", at(2026, 12, 7, 10, 15, 30)},
        {"081109 203615 148 INFO dfs.DataNode: x", at(2008, 11, 9, 20, 36, 15)},
        {"I1207 10:15:30.123456 1 file.cc:1] x", at(2026, 12, 7, 10, 15, 30, 123)},
        {"1765102530 x", 1765102530000LL},
        {"{\"ts\":\"2026-12-07T10:15:30Z\",\"msg\":\"x\"}", at(2026, 12, 7, 10, 15, 30)},
        {"no time here", kNoTime},
        {"", kNoTime},
    };
    for (const Case& c : cases) {
        const std::string l = c.line;
        check_eq(parse_line_time(l.data(), l.size(), 2026), c.want, std::string("time of '") + c.line + "'");
    }
    const int64_t now = at(2026, 12, 7, 15, 0, 0);
    check_eq(parse_user_time("2026-12-07", now, false), at(2026, 12, 7, 0, 0, 0), "--since date");
    check_eq(parse_user_time("2026-12-07 10:15", now, false), at(2026, 12, 7, 10, 15, 0), "--since date and time");
    check_eq(parse_user_time("10:15", now, false), at(2026, 12, 7, 10, 15, 0), "--since time today");
    check_eq(parse_user_time("-30m", now, false), now - 30 * 60000, "--since -30m");
    check_eq(parse_user_time("-2h", now, false), now - 2 * 3600000, "--since -2h");
    check(parse_user_time("2026-12-07", now, true) >= at(2026, 12, 7, 23, 59, 59), "--until a date includes the whole day");
    check_eq(parse_user_time("yesterday-ish", now, false), kNoTime, "nonsense is rejected");
    check_eq(format_time(at(2026, 12, 7, 10, 15, 30)), std::string("2026-12-07 10:15:30"), "format_time");

    // --since/--until select lines by time; lines without one follow their entry
    const std::string text =
        "2026-12-07 10:00:00 INFO a\n"
        "2026-12-07 10:05:00 ERROR b\n"
        "  at continuation\n"
        "2026-12-07 10:10:00 INFO c\n";
    Options o;
    o.since = at(2026, 12, 7, 10, 5, 0);
    o.until = at(2026, 12, 7, 10, 9, 0);
    const Result r = inspect_text(text, o);
    check_eq(r.selected, uint64_t(2), "time range selects the entry with its continuation line");
}

// ---------------------------------------------------------------------------
// Field conditions
// ---------------------------------------------------------------------------

bool where(const char* cond, const std::string& line) {
    FieldCond c;
    std::string err;
    if (!parse_field_cond(cond, c, err)) {
        check(false, std::string("parses: ") + cond);
        return false;
    }
    return eval_field(c, line.data(), line.size());
}

void test_fields() {
    check(where("status>=500", "GET / status=503 took=1ms"), "status>=500 on 503");
    check(!where("status>=500", "status=200"), "status>=500 on 200");
    check(where("status>=500", "{\"status\": 501, \"x\": 1}"), "JSON number field");
    check(!where("status>=500", "status: 404"), "key: value");
    check(where("user=alice", "user=Alice ip=1"), "= ignores case");
    check(where("user=alice", "user=\"alice\""), "quoted value");
    check(!where("user=alice", "username=alice"), "key must match exactly");
    check(where("msg~timeout", "msg=\"read timeout here\""), "~ contains");
    check(where("msg!~timeout", "msg=\"all fine\""), "!~ does not contain");
    check(where("latency_ms>250", "latency_ms=300ms"), "unit after the number is ignored");
    check(!where("latency_ms>250", "latency_ms=200"), "numeric compare");
    check(where("trace_id", "trace_id=abc"), "field present");
    check(!where("trace_id", "x=1"), "field absent");
    check(where("level!=info", "level=warn"), "!=");
    FieldCond c;
    std::string err;
    check(!parse_field_cond("", c, err), "empty condition is an error");
    check(!parse_field_cond(">5", c, err), "condition without a key is an error");

    Options o;
    FieldCond s;
    parse_field_cond("status>=500", s, err);
    o.where.push_back(s);
    const Result r = inspect_text("status=200\nstatus=500\nstatus=503 x\nno status here\n", o);
    check_eq(r.selected, uint64_t(2), "--where selects lines");
}

// ---------------------------------------------------------------------------
// --glob
// ---------------------------------------------------------------------------

void test_glob() {
    using cli::glob_match;
    using cli::glob_matches_path;
    check(glob_match("*.log", "app.log"), "*.log");
    check(!glob_match("*.log", "app.log.1"), "*.log vs app.log.1");
    check(glob_match("app.log*", "app.log.1"), "app.log*");
    check(glob_match("**/*.gz", "a/b/c.gz"), "**/*.gz");
    check(glob_match("**/*.gz", "c.gz"), "**/ matches no folder too");
    check(glob_match("**/x.log", "a/b/x.log"), "**/x.log in a subfolder");
    check(!glob_match("**/x.log", "a/bx.log"), "**/ only restarts after a /");
    check(glob_match("logs/**", "logs/a/b.txt"), "trailing **");
    check(glob_match("a/**/c.txt", "a/b/b2/c.txt"), "** in the middle");
    check(!glob_match("*/x.log", "a/b/x.log"), "* does not cross /");
    check(glob_match("[ab]*.txt", "b1.txt"), "[ab]");
    check(!glob_match("[!a]*", "abc"), "[!a]");
    check(glob_match("?.log", "a.log"), "?");
    check(glob_match("[0-9][0-9].log", "42.log"), "ranges");
    check(glob_matches_path("*.log", "sub\\x.log"), "pattern without / matches the name");
    check(glob_matches_path("sub/*.log", "sub/x.log"), "pattern with / matches the path");
    check(!glob_matches_path("sub/*.log", "other/x.log"), "... and only that path");
}

// ---------------------------------------------------------------------------
// gzip
// ---------------------------------------------------------------------------

void test_gzip(const fs::path& fixtures) {
    const std::string want = read_file(fixtures / "gz" / "sample.txt");
    check(!want.empty(), "fixture gz/sample.txt present");
    for (const char* name : {"sample_stored.gz", "sample_fixed.gz", "sample_dynamic.gz", "sample_multi.gz"}) {
        const std::string in = read_file(fixtures / "gz" / name);
        std::string out, err;
        const bool ok = io::gunzip_memory(reinterpret_cast<const unsigned char*>(in.data()), in.size(), out, err);
        check(ok && out == want, std::string("gunzip ") + name + (ok ? "" : ": " + err));
    }
    const std::string bad = read_file(fixtures / "gz" / "sample_damaged.gz");
    std::string out, err;
    check(!io::gunzip_memory(reinterpret_cast<const unsigned char*>(bad.data()), bad.size(), out, err) && !err.empty(),
          "damaged gzip is reported");
    // truncated stream
    const std::string full = read_file(fixtures / "gz" / "sample_dynamic.gz");
    check(!io::gunzip_memory(reinterpret_cast<const unsigned char*>(full.data()), full.size() / 2, out, err),
          "truncated gzip is reported");

    // The analyzer reads .gz files transparently.
    ThreadPool pool(2);
    Options o;
    o.search = {"timeout"};
    const Query q(o);
    const FileStats s = Analyzer::analyze_file(fixtures / "gz" / "sample_dynamic.gz", pool, &q);
    check(s.ok(), "analyze .gz: " + s.error_message);
    check_eq(s.stats.lines, uint64_t(1500), "lines in the .gz");
    const Result plain = inspect_text(want, o);
    check_eq(s.insights.selected, plain.selected, ".gz search == plain search");
    check(s.compressed_bytes > 0, "compressed size is reported");
    check(is_text_file_name("app.log.gz") && is_text_file_name("app.log.1") && is_text_file_name("syslog.2024-05-01"),
          "rotated and compressed names count as text files");
}

// ---------------------------------------------------------------------------
// Multi-line entries
// ---------------------------------------------------------------------------

void test_multiline() {
    const std::string text =
        "2024-05-01 10:00:00 INFO start\n"
        "2024-05-01 10:00:01 ERROR boom\n"
        "java.lang.IllegalStateException: x\n"
        "\tat a.b(C.java:1)\n"
        "Caused by: java.io.IOException: y\n"
        "\t... 3 more\n"
        "2024-05-01 10:00:02 INFO ok\n"
        "plain continuation without time\n";
    Options o;
    Result r = inspect_text(text, o);
    check_eq(r.errors(), uint64_t(1), "a stack trace is one error entry");
    check_eq(r.continuation_lines, uint64_t(5), "continuation lines");
    check_eq(r.lines, uint64_t(8), "all lines counted");
    o.min_level = Level::Error;
    r = inspect_text(text, o);
    check_eq(r.selected, uint64_t(5), "--errors prints the whole entry");
    size_t cont = 0;
    for (const Match& m : r.matches) cont += (m.flags & kMatchContinuation) != 0;
    check_eq(cont, size_t(4), "continuation lines are marked");

    Options flat;
    flat.multiline = false;
    r = inspect_text(text, flat);
    check(r.errors() >= 2, "without multiline the exception line counts on its own");
    check_eq(r.continuation_lines, uint64_t(0), "no continuation lines without multiline");

    // A chunk that starts inside a stack trace continues it when seeded.
    const size_t cut = text.find("\tat a.b");
    Options e;
    e.min_level = Level::Error;
    const Query q(e);
    ChunkInspector second(q, text.size());
    second.seed(text.data(), cut, true);
    second.feed(text.data() + cut, text.size() - cut, cut);
    second.finish();
    // "\tat ...", "Caused by ...", "\t... 3 more" belong to the ERROR entry
    check_eq(second.result().selected, uint64_t(3), "seeded chunk continues the entry");
}

// ---------------------------------------------------------------------------
// Fast search path == full analysis
// ---------------------------------------------------------------------------

std::string random_log(std::mt19937& rng, size_t lines) {
    static const char* const parts[] = {"INFO", "ERROR", "warn", "disk", "Disk", "timeout", "user=alice", "status=503",
                                        "status=200", "blk_42", "blk_-7", "  ", "\t", "x", "retry", "\xC3\xA4",
                                        "2024-05-01 10:00:00", "exception"};
    std::string s;
    for (size_t i = 0; i < lines; ++i) {
        const size_t words = rng() % 10;
        for (size_t w = 0; w < words; ++w) {
            s += parts[rng() % (sizeof(parts) / sizeof(parts[0]))];
            s += ' ';
        }
        s += (rng() % 4 == 0) ? "\r\n" : "\n";
    }
    if (rng() % 2) s += "disk last line without newline";
    return s;
}

void test_sparse_equals_dense() {
    std::mt19937 rng(99);
    FieldCond st;
    std::string err;
    parse_field_cond("status>=500", st, err);
    for (int round = 0; round < 80; ++round) {
        const std::string text = random_log(rng, 200 + rng() % 400);
        Options o;
        switch (round % 6) {
            case 0: o.search = {"disk"}; break;
            case 1: o.search = {"Disk", "timeout"}; o.exclude = {"retry"}; break;
            case 2: o.regex = {"blk_-?\\d+"}; break;
            case 3: o.search = {"user"}; o.all_of = {"status"}; break;
            case 4: o.where = {st}; break;
            case 5: o.search = {"x"}; o.whole_word = true; break;
        }
        o.groups = false;
        Options fast = o;
        fast.line_stats = false;
        check(Query(fast).sparse(), "query uses the fast path, round " + std::to_string(round));
        const Result a = inspect_text(text, o), b = inspect_text(text, fast);
        bool same = a.selected == b.selected && a.matches.size() == b.matches.size() && a.lines == b.lines;
        for (size_t i = 0; same && i < a.matches.size(); ++i) {
            same = a.matches[i].line == b.matches[i].line && a.matches[i].offset == b.matches[i].offset &&
                   a.matches[i].length == b.matches[i].length;
        }
        check(same, "fast path selects the same lines, round " + std::to_string(round));

        // ... also when fed in small blocks
        Query q(fast);
        ChunkInspector ci(q, text.size());
        for (size_t off = 0; off < text.size();) {
            const size_t n = std::min(text.size() - off, static_cast<size_t>(1 + rng() % 300));
            ci.feed(text.data() + off, n, off);
            off += n;
        }
        ci.finish();
        const Result c = ChunkInspector::merge({std::move(ci.result())}, UINT64_MAX, 1000);
        check(c.selected == b.selected && c.lines == b.lines, "fast path, streamed, round " + std::to_string(round));
    }
}

void test_highlighter() {
    Options o;
    o.search = {"disk"};
    o.regex = {"\\d+ms"};
    const Query q(o);
    Highlighter h(q);
    const std::string line = "disk 250ms DISK";
    const auto spans = h.spans(line.data(), line.size());
    const std::vector<std::pair<size_t, size_t>> want = {{0, 4}, {5, 10}, {11, 15}};
    check(spans == want, "highlight spans for text and regex hits");
}

void test_count_newlines() {
    std::mt19937 rng(5);
    std::vector<char> buf(4096);
    for (int round = 0; round < 500; ++round) {
        const size_t off = rng() % 64, n = rng() % (buf.size() - off);
        for (char& c : buf) c = (rng() % 9 == 0) ? '\n' : static_cast<char>('a' + rng() % 26);
        const size_t want = static_cast<size_t>(std::count(buf.begin() + static_cast<long>(off),
                                                           buf.begin() + static_cast<long>(off + n), '\n'));
        if (count_newlines(buf.data() + off, n) != want) {
            check(false, "count_newlines, round " + std::to_string(round));
            return;
        }
    }
    check(true, "count_newlines");
}

} // namespace

int main(int argc, char** argv) {
    const fs::path fixtures = argc > 1 ? fs::u8path(argv[1]) : fs::path("tests/fixtures");
    test_regex_against_std();
    test_regex_details();
    test_timestamps();
    test_fields();
    test_glob();
    test_gzip(fixtures);
    test_multiline();
    test_sparse_equals_dense();
    test_highlighter();
    test_count_newlines();
    std::fprintf(stderr, "%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
