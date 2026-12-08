// Damaged and hostile input: random binary, NUL bytes, broken UTF-8 and
// UTF-16, huge lines, lines without line breaks, only CRs, broken JSON and
// timestamps, damaged and truncated gzip, and logs with random corruption.
//
// For every file and several queries this checks that nothing crashes, that
// the analysis on 1 thread equals the one on 4 threads (the file is cut into
// chunks there), that the results are consistent (counts add up, stored
// lines lie inside the file and can be read back), and that the window
// draws them.

#include "../src/analyzer.hpp"
#include "../src/gui/app.hpp"
#include "../src/gui/canvas.hpp"
#include "../src/inspect/line_reader.hpp"
#include "../src/pool.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <random>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace fastlog;

namespace {

int failures = 0;
int checks = 0;

void check(bool ok, const std::string& what) {
    ++checks;
    if (!ok) {
        ++failures;
        if (failures < 60) std::printf("FAIL: %s\n", what.c_str());
    }
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write_file(const fs::path& p, const std::string& s) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

// ---------------------------------------------------------------------------
// Inputs
// ---------------------------------------------------------------------------

std::string normal_log(std::mt19937& rng, size_t bytes) {
    static const char* const msgs[] = {
        "2024-05-01 10:00:01 INFO request served in 12 ms",
        "2024-05-01 10:00:02 ERROR db connection refused (id 4711)",
        "2024-05-01T10:00:03.123Z WARN slow query took 1200 ms status=503",
        "May  1 10:00:04 host app[12]: error: disk full",
        "{\"ts\":\"2024-05-01T10:00:05Z\",\"level\":\"error\",\"msg\":\"timeout\",\"status\":500}",
        "level=warn ts=2024-05-01T10:00:06Z msg=\"retry\" status=429",
        "Exception in thread \"main\" java.lang.NullPointerException",
        "\tat com.example.Service.call(Service.java:42)",
        "Traceback (most recent call last):",
        "  File \"app.py\", line 3, in <module>",
        "127.0.0.1 - - [01/May/2024:10:00:07 +0000] \"GET / HTTP/1.1\" 500 12",
        "[2024-05-01 10:00:08,123] FATAL out of memory"};
    std::string s;
    while (s.size() < bytes) {
        s += msgs[rng() % (sizeof(msgs) / sizeof(msgs[0]))];
        s += rng() % 5 == 0 ? "\r\n" : "\n";
    }
    return s;
}

std::string random_bytes(std::mt19937& rng, size_t n) {
    std::string s(n, '\0');
    for (char& c : s) c = static_cast<char>(rng());
    return s;
}

// Random damage: bytes flipped, inserted, deleted; NULs, CRs, 0xFF, cut
// UTF-8 sequences.
std::string corrupt(std::string s, std::mt19937& rng, size_t edits) {
    static const char* const junk[] = {"\0", "\r", "\xFF", "\xC3", "\xE2\x82", "\xF0\x9F\x98", "\n\n\n", "\x1b[31m",
                                       "\xED\xA0\x80", "\"", "{", "level=", "2024-99-99 99:99:99", "\t\t\t"};
    for (size_t e = 0; e < edits && !s.empty(); ++e) {
        const size_t at = rng() % s.size();
        switch (rng() % 4) {
        case 0: s[at] = static_cast<char>(rng()); break;
        case 1: s.erase(at, 1 + rng() % 40); break;
        case 2: {
            const char* j = junk[rng() % (sizeof(junk) / sizeof(junk[0]))];
            s.insert(at, j, j[0] ? std::char_traits<char>::length(j) : 1);
            break;
        }
        default: s.insert(at, random_bytes(rng, 1 + rng() % 30)); break;
        }
    }
    return s;
}

std::string utf16(const std::string& ascii, bool be) {
    std::string s;
    for (char c : ascii) {
        if (be) s += '\0';
        s += c;
        if (!be) s += '\0';
    }
    return s;
}

struct Input {
    std::string name;
    std::string data;
    bool gz = false; // a damaged .gz may fail with an error
};

std::vector<Input> make_inputs(const fs::path& fixtures) {
    std::mt19937 rng(20241208);
    std::vector<Input> v;
    v.push_back({"empty", ""});
    v.push_back({"one newline", "\n"});
    v.push_back({"one CR", "\r"});
    v.push_back({"one byte", "E"});
    v.push_back({"binary 100k", random_bytes(rng, 100000)});
    v.push_back({"binary 6M", random_bytes(rng, 6u << 20)});
    v.push_back({"NULs 300k", std::string(300000, '\0')});
    {
        std::string s = normal_log(rng, 200000);
        for (size_t i = 0; i < s.size(); i += 97) s[i] = '\0';
        v.push_back({"NULs in lines", s});
    }
    {
        std::string s;
        for (int i = 0; i < 200000; ++i) s += "ERROR only CR line " + std::to_string(i) + "\r";
        v.push_back({"only CR", s});
    }
    v.push_back({"only newlines 6M", std::string(6u << 20, '\n')});
    v.push_back({"only CRLF 1M", [] {
                     std::string s;
                     for (int i = 0; i < 500000; ++i) s += "\r\n";
                     return s;
                 }()});
    {
        // One line of 20 MB without a line break, an error at its end.
        std::string s(20u << 20, 'x');
        s += " ERROR at the end of a huge line";
        v.push_back({"huge line, no break", s});
    }
    {
        std::string s = normal_log(rng, 100000);
        s += "ERROR " + std::string(3u << 20, 'y') + " timeout status=500\n";
        s += normal_log(rng, 100000);
        s += std::string(2u << 20, 'z') + " ERROR keyword after 2 MB\n";
        s += normal_log(rng, 100000);
        v.push_back({"long lines", s});
    }
    {
        // Lines of 70 KB (just past what the line reader shows of a line).
        std::string s;
        for (int i = 0; i < 100; ++i) s += "WARN " + std::string(70000, 'a' + i % 26) + "\n";
        v.push_back({"70 KB lines", s});
    }
    {
        std::string s;
        static const char* const bad[] = {"\xC3", "\xE2\x82", "\xF0\x9F\x98", "\x80", "\xBF\xBF", "\xC0\xAF",
                                          "\xED\xA0\x80", "\xF8\x88\x80\x80\x80", "\xFE\xFF", "\xF4\x90\x80\x80"};
        for (int i = 0; i < 50000; ++i) {
            s += "ERROR caf";
            s += bad[rng() % 10];
            s += " end\n";
        }
        v.push_back({"broken UTF-8", s});
    }
    {
        std::string s = std::string("\xEF\xBB\xBF") + normal_log(rng, 300000);
        s += "\xC3"; // cut in the last character
        v.push_back({"UTF-8 BOM, cut at end", s});
    }
    {
        std::string s = std::string("\xFF\xFE", 2) + utf16(normal_log(rng, 300000), false);
        s += 'E'; // odd length
        v.push_back({"UTF-16LE odd length", s});
    }
    {
        std::string s = std::string("\xFE\xFF", 2) + utf16(normal_log(rng, 300000), true);
        v.push_back({"UTF-16BE BOM", s});
    }
    v.push_back({"UTF-16LE no BOM", utf16(normal_log(rng, 300000), false)});
    {
        std::string s = std::string("\xFF\xFE", 2) + utf16(normal_log(rng, 100000), false);
        for (int i = 0; i < 2000; ++i) {
            const size_t at = 2 + 2 * (rng() % ((s.size() - 2) / 2));
            s[at] = '\x00';
            s[at + 1] = static_cast<char>(0xD8 + rng() % 8); // unpaired surrogates
        }
        v.push_back({"UTF-16 broken surrogates", s});
    }
    {
        std::string s = std::string("\xFF\xFE", 2) + utf16(normal_log(rng, 6u << 20), false);
        v.push_back({"UTF-16LE 12M (chunked)", s});
    }
    v.push_back({"BOM only", "\xEF\xBB\xBF"});
    v.push_back({"UTF-16 BOM only", std::string("\xFF\xFE", 2)});
    {
        std::string s;
        static const char* const ts[] = {"2024-13-45 99:99:99", "0000-00-00 00:00:00", "9999-12-31 23:59:59",
                                         "2024-02-30T25:61:61Z", "99999999999999999999", "1714557600",
                                         "1714557600123", "Feb 30 24:00:00", "[]", "2024-05-01 10:00:00 +99:99",
                                         "-2024-05-01", "2024-05-01T10:00:00.99999999999999999Z"};
        for (int i = 0; i < 30000; ++i) s += std::string(ts[rng() % 12]) + " ERROR odd time " + std::to_string(i) + "\n";
        v.push_back({"broken timestamps", s});
    }
    {
        std::string s;
        static const char* const js[] = {"{\"level\":\"error\",\"msg\":\"unclosed",
                                         "{\"level\":",
                                         "{\"level\":null,\"status\":\"500\"}",
                                         "{\"level\":{\"nested\":[1,2,{\"a\":\"error\"}]},\"status\":1e999}",
                                         "{{{{{{{{{{{{{{{{{{{{{{{{{{{{{{{{{{{{{{{{\"level\":\"warn\"",
                                         "{\"msg\":\"\\\"escaped \\u00e4 \\uD800 level=error\\\"\"}",
                                         "level= status= =error ==== level=\"",
                                         "status=99999999999999999999999999 level=fatal",
                                         "{\"status\": -0.0e-0, \"level\": \"ERROR\"}"};
        for (int i = 0; i < 30000; ++i) s += std::string(js[rng() % 9]) + "\n";
        v.push_back({"broken JSON and fields", s});
    }
    {
        const std::string base = normal_log(rng, 400000);
        for (int k = 0; k < 40; ++k) v.push_back({"corrupted log " + std::to_string(k), corrupt(base, rng, 1 + rng() % 400)});
        v.push_back({"corrupted log 7M", corrupt(normal_log(rng, 7u << 20), rng, 3000)});
    }
    // gzip: truncated at many places, bit flips, garbage after the end.
    const std::string gz = read_file(fixtures / "gz" / "sample_dynamic.gz");
    if (!gz.empty()) {
        for (size_t cut : {size_t(0), size_t(1), size_t(2), size_t(9), size_t(10), size_t(11), size_t(17), size_t(40),
                           gz.size() / 3, gz.size() / 2, gz.size() - 9, gz.size() - 8, gz.size() - 4, gz.size() - 1})
            v.push_back({"gz cut at " + std::to_string(cut), gz.substr(0, std::min(cut, gz.size())), true});
        for (int k = 0; k < 30; ++k) {
            std::string g = gz;
            for (int e = 0; e < 1 + k % 5; ++e) g[10 + rng() % (g.size() - 10)] ^= static_cast<char>(1 << (rng() % 8));
            v.push_back({"gz bit flips " + std::to_string(k), g, true});
        }
        v.push_back({"gz garbage after", gz + random_bytes(rng, 1000), true});
        v.push_back({"gz twice", gz + gz, true});
        std::string huge_isize = gz;
        huge_isize[huge_isize.size() - 1] = '\xFF'; // claims ~4 GB of output
        v.push_back({"gz wrong size", huge_isize, true});
        v.push_back({"gz header only", std::string("\x1F\x8B\x08\x00\x00\x00\x00\x00\x00\x03", 10), true});
        v.push_back({"gz random body", std::string("\x1F\x8B\x08\x00\x00\x00\x00\x00\x00\x03", 10) + random_bytes(rng, 50000), true});
    }
    return v;
}

// ---------------------------------------------------------------------------
// Checks
// ---------------------------------------------------------------------------

std::vector<inspect::Options> queries() {
    std::vector<inspect::Options> v;
    {
        inspect::Options o; // all lines, everything collected (like the window)
        o.all_lines = true;
        o.timeline = true;
        o.match_times = true;
        o.max_stored = 2000000;
        v.push_back(o);
    }
    {
        inspect::Options o;
        o.min_level = inspect::Level::Warning;
        o.timeline = true;
        v.push_back(o);
    }
    {
        inspect::Options o;
        o.regex = {"(err|warn)[a-z]*\\s+\\w+", "^\\s*at "};
        o.search = {"timeout", "\xC3\xA4"};
        o.exclude = {"skip"};
        o.case_mode = inspect::CaseMode::Insensitive;
        inspect::FieldCond c;
        std::string err;
        inspect::parse_field_cond("status>=500", c, err);
        o.where = {c};
        v.push_back(o);
        o.where.clear();
        o.regex.clear();
        o.whole_word = true;
        o.since = 1714557600000; // 2024-05-01 10:00 UTC
        o.until = 1714561200000;
        o.multiline = false;
        o.search = {"error"};
        v.push_back(o);
    }
    return v;
}

std::string diff(const FileStats& a, const FileStats& b) {
    if (a.status != b.status) return "status";
    if (!a.ok()) return "";
    if (a.total_bytes != b.total_bytes || a.encoding != b.encoding) return "size/encoding";
    const ChunkStats &s = a.stats, &t = b.stats;
    if (s.lines != t.lines || s.empty_lines != t.empty_lines || s.line_length_sum != t.line_length_sum ||
        s.max_line_length != t.max_line_length || s.ascii_chars != t.ascii_chars ||
        s.non_ascii_chars != t.non_ascii_chars || s.invalid_sequences != t.invalid_sequences ||
        s.crlf_count != t.crlf_count || s.lf_count != t.lf_count || s.delimiters != t.delimiters)
        return "byte stats";
    const inspect::Result &x = a.insights, &y = b.insights;
    if (x.lines != y.lines || x.level_lines != y.level_lines || x.continuation_lines != y.continuation_lines ||
        x.keyword_lines != y.keyword_lines || x.selected != y.selected || x.lines_with_level_field != y.lines_with_level_field)
        return "counts";
    if (x.time_first != y.time_first || x.time_last != y.time_last || x.time_unit != y.time_unit ||
        x.time_counts.size() != y.time_counts.size())
        return "time";
    if (x.pos_errors != y.pos_errors || x.pos_warnings != y.pos_warnings) return "positions";
    if (x.matches.size() != y.matches.size()) return "match count";
    for (size_t i = 0; i < x.matches.size(); ++i) {
        const auto &p = x.matches[i], &q = y.matches[i];
        if (p.line != q.line || p.offset != q.offset || p.length != q.length || p.level != q.level ||
            p.flags != q.flags || p.time != q.time)
            return "match " + std::to_string(i);
    }
    if (x.groups.size() != y.groups.size()) return "groups";
    return "";
}

void check_consistent(const FileStats& f, const fs::path& path, const inspect::Options& o, const std::string& what) {
    if (!f.ok()) return;
    const inspect::Result& r = f.insights;
    if (o.line_stats) {
        const uint64_t entries = std::accumulate(r.level_lines.begin(), r.level_lines.end(), uint64_t(0));
        check(entries + r.continuation_lines == r.lines, what + ": entries + continuation lines == lines");
    }
    check(r.lines == f.stats.lines, what + ": inspected lines " + std::to_string(r.lines) + " == counted lines " +
                                        std::to_string(f.stats.lines));
    check(r.selected >= r.matches.size(), what + ": selected >= stored");
    const uint64_t pe = std::accumulate(r.pos_errors.begin(), r.pos_errors.end(), uint64_t(0));
    const uint64_t pw = std::accumulate(r.pos_warnings.begin(), r.pos_warnings.end(), uint64_t(0));
    check(pe == r.errors() && pw == r.warnings(), what + ": position histogram adds up");
    const inspect::PositionHistogram h = inspect::position_histogram(r, f.total_bytes);
    check(std::accumulate(h.errors.begin(), h.errors.end(), uint64_t(0)) == pe, what + ": histogram columns add up");
    uint64_t prev_line = 0, prev_off = 0;
    bool ordered = true, inside = true;
    for (const auto& m : r.matches) {
        if (m.line <= prev_line || (prev_line && m.offset <= prev_off)) ordered = false;
        if (m.line == 0 || m.line > r.lines || m.offset >= std::max<uint64_t>(f.total_bytes, 1)) inside = false;
        prev_line = m.line;
        prev_off = m.offset;
    }
    check(ordered, what + ": stored lines in order");
    check(inside, what + ": stored lines inside the file");
    if (!r.matches.empty()) {
        // Read some of them back, as the window and the CLI do.
        inspect::LineReader rd;
        const auto enc = f.encoding == FileStats::Encoding::UTF16LE   ? inspect::SourceEncoding::Utf16LE
                         : f.encoding == FileStats::Encoding::UTF16BE ? inspect::SourceEncoding::Utf16BE
                                                                      : inspect::SourceEncoding::Auto;
        const fs::path src = f.compressed_bytes ? fs::u8path(f.path_utf8) : path;
        if (rd.open(src, enc, f.data_start)) {
            for (size_t i = 0; i < r.matches.size(); i += 1 + r.matches.size() / 50) {
                bool tr = false;
                const std::string t = rd.text_at(r.matches[i].offset, 64 * 1024, &tr);
                check(t.size() <= 4 * 64 * 1024, what + ": read-back size");
                const uint64_t nx = rd.next_line_start(r.matches[i].offset);
                check(nx == inspect::LineReader::kNone || nx > r.matches[i].offset, what + ": next line start");
                const uint64_t pv = rd.prev_line_start(r.matches[i].offset);
                check(pv == inspect::LineReader::kNone || pv < r.matches[i].offset, what + ": previous line start");
            }
        } else {
            check(false, what + ": read back: " + rd.describe_error());
        }
    }
}

void run_library(const std::vector<Input>& inputs, const fs::path& dir) {
    ThreadPool one(1), four(4);
    const auto qs = queries();
    for (size_t i = 0; i < inputs.size(); ++i) {
        const Input& in = inputs[i];
        const fs::path path = dir / (std::to_string(i) + (in.gz ? ".log.gz" : ".log"));
        write_file(path, in.data);
        // Byte statistics only.
        const FileStats s1 = Analyzer::analyze_file(path, one);
        const FileStats s4 = Analyzer::analyze_file(path, four);
        check(diff(s1, s4).empty(), in.name + " (stats): 1 thread == 4 threads: " + diff(s1, s4));
        if (!in.gz) check(s4.ok(), in.name + ": readable");
        else if (!s4.ok()) check(!s4.error_message.empty(), in.name + ": error message");
        for (size_t k = 0; k < qs.size(); ++k) {
            const inspect::Query q(qs[k]);
            const std::string what = in.name + " / query " + std::to_string(k);
            check(q.error().empty(), what + ": query compiles: " + q.error());
            const FileStats a = Analyzer::analyze_file(path, one, &q);
            const FileStats b = Analyzer::analyze_file(path, four, &q);
            check(diff(a, b).empty(), what + ": 1 thread == 4 threads: " + diff(a, b));
            check_consistent(b, path, qs[k], what);
            // Live mode style: up to the last line break, then the rest.
            if (!in.gz && b.ok() && in.data.size() > 4) {
                AnalyzeOptions o;
                o.query = &q;
                o.complete_lines = true;
                const FileStats head = Analyzer::analyze_file(path, four, o);
                check(head.ok() && head.analyzed_end <= head.total_bytes, what + ": complete lines");
                AnalyzeOptions o2;
                o2.query = &q;
                o2.from = head.analyzed_end;
                o2.entry = &head.insights.end_entry;
                const FileStats tail = Analyzer::analyze_file(path, four, o2);
                inspect::ResultMerger m(qs[k].max_stored);
                inspect::Result hr = head.insights;
                m.start_from(std::move(hr));
                m.add(inspect::Result(tail.insights));
                const inspect::Result joined = m.finish(500);
                check(joined.lines == b.insights.lines && joined.selected == b.insights.selected &&
                          joined.level_lines == b.insights.level_lines && joined.matches.size() == b.insights.matches.size(),
                      what + ": head + rest == whole");
            }
        }
    }
}

// The window opens every file, with every filter, and draws it.
void run_window(const std::vector<Input>& inputs, const fs::path& dir) {
    gui::Canvas canvas;
    canvas.resize(1280, 800);
    gui::Input in;
    for (size_t i = 0; i < inputs.size(); ++i) {
        const fs::path path = dir / (std::to_string(i) + (inputs[i].gz ? ".log.gz" : ".log"));
        gui::App app(4);
        app.open({path.u8string()});
        app.wait_idle();
        app.frame(canvas, in, 100);
        for (int filter : {0, 1, 2}) {
            app.set_level_filter(filter);
            app.wait_idle();
            app.frame(canvas, in, 100);
            app.select_row(0);
            app.frame(canvas, in, 100);
            app.select_row(1000000000);
            app.frame(canvas, in, 100);
        }
        app.set_regex(true);
        app.set_search("(a|b)*c[");
        app.wait_idle();
        app.frame(canvas, in, 100);
        app.set_search("e.r");
        app.wait_idle();
        app.frame(canvas, in, 125);
        app.set_live(true);
        app.live_check_now();
        app.wait_idle();
        app.frame(canvas, in, 100);
        ++checks; // drew without crashing
    }
}

} // namespace

int main(int argc, char** argv) {
    const fs::path fixtures = argc > 1 ? fs::u8path(argv[1]) : fs::path("tests/fixtures");
    const fs::path dir = argc > 2 ? fs::u8path(argv[2]) : fs::temp_directory_path() / "fastlog_robust_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const auto inputs = make_inputs(fixtures);
    run_library(inputs, dir);
    run_window(inputs, dir);
    if (failures == 0 && argc <= 3) fs::remove_all(dir, ec); // keep the files of a failed run (or: 3rd argument)
    std::printf("%zu inputs, %d checks, %d failures\n", inputs.size(), checks, failures);
    return failures ? 1 : 0;
}
