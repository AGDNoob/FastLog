// Live mode of the window: a file that grows is analyzed only from where the
// last analysis stopped, and the new part is added to what is shown. These
// tests drive the App without a window, append to log files in many ways and
// check after every step that what is shown equals a fresh analysis of the
// whole file.

#include "../src/analyzer.hpp"
#include "../src/gui/app.hpp"
#include "../src/pool.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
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
        std::printf("FAIL: %s\n", what.c_str());
    }
}

void write_file(const fs::path& p, const std::string& s) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

void append_file(const fs::path& p, const std::string& s) {
    std::ofstream out(p, std::ios::binary | std::ios::app);
    out.write(s.data(), static_cast<std::streamsize>(s.size()));
}

// What differs between two results, or "" if nothing does. Groups are
// compared as a set: groups with the same count may come in another order.
std::string diff(const FileStats& a, const FileStats& b) {
    if (a.total_bytes != b.total_bytes) return "total_bytes";
    if (a.analyzed_end != b.analyzed_end) return "analyzed_end";
    if (a.encoding != b.encoding) return "encoding";
    const ChunkStats &s = a.stats, &t = b.stats;
    if (s.lines != t.lines || s.empty_lines != t.empty_lines || s.line_length_sum != t.line_length_sum ||
        s.max_line_length != t.max_line_length || s.ascii_chars != t.ascii_chars ||
        s.non_ascii_chars != t.non_ascii_chars || s.invalid_sequences != t.invalid_sequences ||
        s.crlf_count != t.crlf_count || s.lf_count != t.lf_count || s.delimiters != t.delimiters)
        return "stats";
    const inspect::Result &x = a.insights, &y = b.insights;
    if (x.lines != y.lines) return "lines " + std::to_string(x.lines) + " vs " + std::to_string(y.lines);
    if (x.level_lines != y.level_lines) return "level_lines";
    if (x.continuation_lines != y.continuation_lines) return "continuation_lines";
    if (x.lines_with_level_field != y.lines_with_level_field) return "lines_with_level_field";
    if (x.keyword_lines != y.keyword_lines) return "keyword_lines";
    if (x.selected != y.selected) return "selected";
    if (x.time_first != y.time_first || x.time_last != y.time_last) return "time range";
    if (x.time_unit != y.time_unit) return "time_unit";
    if (x.time_counts.size() != y.time_counts.size()) return "time_counts size";
    for (size_t i = 0; i < x.time_counts.size(); ++i) {
        const auto &p = x.time_counts[i], &q = y.time_counts[i];
        if (p.t != q.t || p.errors != q.errors || p.warnings != q.warnings) return "time_counts";
    }
    if (x.pos_unit != y.pos_unit) return "pos_unit";
    if (x.pos_errors != y.pos_errors || x.pos_warnings != y.pos_warnings) return "position histogram";
    if (x.matches.size() != y.matches.size())
        return "matches " + std::to_string(x.matches.size()) + " vs " + std::to_string(y.matches.size());
    for (size_t i = 0; i < x.matches.size(); ++i) {
        const auto &p = x.matches[i], &q = y.matches[i];
        if (p.line != q.line || p.offset != q.offset || p.length != q.length || p.level != q.level ||
            p.flags != q.flags || p.time != q.time)
            return "match " + std::to_string(i) + " (line " + std::to_string(q.line) + ")";
    }
    if (x.grouped_lines != y.grouped_lines) return "grouped_lines";
    auto key = [](const inspect::Result& r) {
        std::vector<std::string> v;
        for (const auto& g : r.groups)
            v.push_back(g.pattern + "|" + std::to_string(g.count) + "|" + std::to_string(g.first_line) + "|" +
                        std::to_string(g.first_offset) + "|" + std::to_string(static_cast<int>(g.level)));
        std::sort(v.begin(), v.end());
        return v;
    };
    if (key(x) != key(y)) return "groups";
    if (x.end_entry.open != y.end_entry.open || x.end_entry.has_time != y.end_entry.has_time ||
        x.end_entry.level != y.end_entry.level || x.end_entry.time != y.end_entry.time ||
        x.end_entry.last_time != y.end_entry.last_time)
        return "end_entry";
    if (x.open_last_line != y.open_last_line) return "open_last_line";
    return "";
}

ThreadPool& pool() {
    static ThreadPool p(4);
    return p;
}

// One live step: look for changes, wait, compare with a fresh analysis.
void step(gui::App& app, const fs::path& file, const std::string& what) {
    app.live_check_now();
    app.wait_idle();
    const FileStats* shown = app.shown_file();
    const inspect::Options* opt = app.shown_options();
    if (!shown || !opt) {
        check(false, what + ": nothing shown");
        return;
    }
    const inspect::Query q(*opt);
    AnalyzeOptions o;
    o.query = &q;
    o.complete_lines = true;
    o.keep_groups = 2000;
    const FileStats fresh = Analyzer::analyze_file(file, pool(), o);
    const std::string d = diff(*shown, fresh);
    check(d.empty(), what + ": " + d);
}

std::string stamp(int64_t sec) {
    char buf[32];
    const int64_t h = (sec / 3600) % 24, m = (sec / 60) % 60, s = sec % 60;
    std::snprintf(buf, sizeof buf, "2024-05-01 %02d:%02d:%02d", static_cast<int>(h), static_cast<int>(m),
                  static_cast<int>(s));
    return buf;
}

// A log in the usual shape, with stack traces, numbers that differ, and now
// and then a long line.
std::string log_lines(std::mt19937& rng, int n, int64_t& sec, const char* nl = "\n") {
    static const char* const msgs[] = {
        "INFO request served in # ms",       "ERROR db connection refused (id 4711)",
        "WARN slow query took 1200 ms",      "DEBUG cache hit for key user:42",
        "ERROR disk /dev/sda1 full",         "INFO user 17 logged in",
        "WARN retry 3 of 5 for job 99",      "FATAL out of memory",
        "INFO disk check ok",                "ERROR Exception in thread \"main\" java.lang.NullPointerException"};
    std::string s;
    for (int i = 0; i < n; ++i) {
        sec += rng() % 3;
        const char* m = msgs[rng() % 10];
        s += stamp(sec) + " " + m + " " + std::to_string(rng() % 100000);
        if (rng() % 40 == 0) s += " " + std::string(rng() % 3000, 'x');
        s += nl;
        if (std::string(m).find("Exception") != std::string::npos) {
            const int frames = 1 + static_cast<int>(rng() % 4);
            for (int f = 0; f < frames; ++f) s += "\tat com.example.Service.call(Service.java:" + std::to_string(f) + ")" + nl;
        }
    }
    return s;
}

// The same file seen with several filters (all lines, warnings and up,
// a search).
struct Setup {
    const char* name;
    int level;
    const char* search;
};
const Setup kSetups[] = {{"all lines", 0, ""}, {"warnings+", 1, ""}, {"search disk", 0, "disk"}};

void run_scenarios(const fs::path& dir) {
    for (const Setup& setup : kSetups) {
        std::mt19937 rng(1234);
        const fs::path file = dir / "live.log";
        int64_t sec = 0;
        write_file(file, log_lines(rng, 200, sec));

        gui::App app(4);
        app.open({file.u8string()});
        app.wait_idle();
        app.set_level_filter(setup.level);
        app.set_search(setup.search);
        app.wait_idle();
        app.set_live(true);
        const std::string pre = std::string(setup.name) + ": ";
        step(app, file, pre + "unchanged");

        append_file(file, log_lines(rng, 50, sec));
        step(app, file, pre + "50 lines appended");

        // A line written in two parts: first without its line break.
        append_file(file, stamp(sec) + " ERROR half a li");
        step(app, file, pre + "partial line");
        append_file(file, "ne about disk\n");
        step(app, file, pre + "partial line completed");

        // A stack trace whose frames arrive in later writes.
        append_file(file, stamp(++sec) + " ERROR Exception in worker\n");
        step(app, file, pre + "exception line");
        append_file(file, "\tat a.b.C.run(C.java:1)\n\tat a.b.C.main(C.java:9)\n");
        step(app, file, pre + "stack frames appended");
        append_file(file, "Caused by: java.io.IOException: disk\n");
        step(app, file, pre + "caused by appended");

        // CRLF lines, a CR in one write and the LF in the next.
        append_file(file, log_lines(rng, 20, sec, "\r\n"));
        step(app, file, pre + "CRLF lines");
        append_file(file, stamp(sec) + " WARN split crlf\r");
        step(app, file, pre + "CR without LF");
        append_file(file, "\n");
        step(app, file, pre + "LF after CR");

        // Many small writes.
        for (int i = 0; i < 30; ++i) {
            append_file(file, log_lines(rng, 1 + static_cast<int>(rng() % 5), sec));
            step(app, file, pre + "small write " + std::to_string(i));
        }

        // A big write: the new part is analyzed in parallel chunks.
        append_file(file, log_lines(rng, 120000, sec));
        step(app, file, pre + "big write");

        // Non-ASCII text.
        append_file(file, stamp(sec) + " ERROR Datei \xC3\xA4nderung fehlgeschlagen\n");
        step(app, file, pre + "UTF-8 line");

        // Log rotation: the file starts again, smaller.
        write_file(file, log_lines(rng, 30, sec));
        step(app, file, pre + "rotated (smaller)");
        append_file(file, log_lines(rng, 10, sec));
        step(app, file, pre + "appended after rotation");

        // Replaced by a bigger file with other first bytes.
        std::string bigger = "# new log\n" + log_lines(rng, 400, sec);
        write_file(file, bigger);
        step(app, file, pre + "replaced (bigger, other head)");
        append_file(file, log_lines(rng, 5, sec));
        step(app, file, pre + "appended after replace");

        // Live off: a last line without a line break shows up.
        append_file(file, stamp(sec) + " ERROR last line, no break");
        step(app, file, pre + "partial line before live off");
        app.set_live(false);
        app.wait_idle();
        {
            const FileStats* shown = app.shown_file();
            const inspect::Query q(*app.shown_options());
            const FileStats fresh = Analyzer::analyze_file(file, pool(), &q);
            check(shown && diff(*shown, fresh).empty(),
                  pre + "live off shows the whole file: " + (shown ? diff(*shown, fresh) : "nothing"));
        }

        // Live on again, after the whole file (including the open line)
        // was shown: the next change analyzes everything again.
        app.set_live(true);
        append_file(file, " - continued\n");
        step(app, file, pre + "line completed after live on");
        append_file(file, log_lines(rng, 10, sec));
        step(app, file, pre + "appended after live on");
    }
}

// UTF-16 LE with BOM: the analysis continues in UTF-16.
void run_utf16(const fs::path& dir) {
    auto u16 = [](const std::string& ascii) {
        std::string s;
        for (char c : ascii) {
            s += c;
            s += '\0';
        }
        return s;
    };
    const fs::path file = dir / "live16.log";
    std::mt19937 rng(99);
    int64_t sec = 0;
    write_file(file, std::string("\xFF\xFE", 2) + u16(log_lines(rng, 100, sec)));
    gui::App app(4);
    app.open({file.u8string()});
    app.wait_idle();
    app.set_live(true);
    step(app, file, "utf16: unchanged");
    append_file(file, u16(log_lines(rng, 40, sec)));
    step(app, file, "utf16: appended");
    append_file(file, u16(stamp(sec) + " ERROR half"));
    step(app, file, "utf16: partial line");
    append_file(file, u16(" done\n"));
    step(app, file, "utf16: completed");
}

// Many files in a folder, some of them growing.
void run_folder(const fs::path& dir) {
    const fs::path sub = dir / "folder";
    fs::create_directories(sub);
    std::mt19937 rng(5);
    int64_t sec = 0;
    for (int i = 0; i < 6; ++i) write_file(sub / ("f" + std::to_string(i) + ".log"), log_lines(rng, 50 + i * 10, sec));
    gui::App app(4);
    app.open({sub.u8string()});
    app.wait_idle();
    app.set_live(true);
    for (int round = 0; round < 5; ++round) {
        for (int i = round % 2; i < 6; i += 2)
            append_file(sub / ("f" + std::to_string(i) + ".log"), log_lines(rng, 3 + round, sec));
        app.live_check_now();
        app.wait_idle();
        const FileStats* shown = app.shown_file();
        check(shown != nullptr, "folder: shown");
        if (!shown) return;
        const inspect::Query q(*app.shown_options());
        AnalyzeOptions o;
        o.query = &q;
        o.complete_lines = true;
        o.keep_groups = 2000;
        const FileStats fresh = Analyzer::analyze_file(fs::u8path(shown->source_path_utf8), pool(), o);
        const std::string d = diff(*shown, fresh);
        check(d.empty(), "folder round " + std::to_string(round) + ": " + d);
    }
}

} // namespace

int main(int argc, char** argv) {
    const fs::path dir = argc > 1 ? fs::u8path(argv[1]) : fs::temp_directory_path() / "fastlog_live_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    run_scenarios(dir);
    run_utf16(dir);
    run_folder(dir);
    fs::remove_all(dir, ec);
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
