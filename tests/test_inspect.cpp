// Tests for the line inspector: multi-literal matcher (AVX2 vs scalar vs a
// naive oracle), level/keyword classification, chunk/streaming invariance,
// and reading lines back by offset.

#include "inspect/inspector.hpp"
#include "inspect/line_reader.hpp"
#include "kernel/dispatch.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

using namespace fastlog::inspect;

namespace {

int g_checks = 0, g_failures = 0;

void check(bool cond, const std::string& what) {
    ++g_checks;
    if (!cond) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

template <class T>
void check_eq(const T& a, const T& b, const std::string& what) {
    ++g_checks;
    if (!(a == b)) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

// ---------------------------------------------------------------------------
// Matcher
// ---------------------------------------------------------------------------

std::vector<std::pair<uint32_t, uint32_t>> naive_find(const std::string& text, const std::vector<Literal>& lits) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    for (size_t i = 0; i < text.size(); ++i) {
        for (size_t l = 0; l < lits.size(); ++l) {
            const std::string& t = lits[l].text;
            if (i + t.size() > text.size()) continue;
            bool eq = true;
            for (size_t k = 0; k < t.size() && eq; ++k) {
                const auto a = static_cast<unsigned char>(text[i + k]), b = static_cast<unsigned char>(t[k]);
                eq = lits[l].case_sensitive ? a == b : ascii_upper(a) == ascii_upper(b);
            }
            if (eq) out.push_back({static_cast<uint32_t>(i), static_cast<uint32_t>(l)});
        }
    }
    return out;
}

std::vector<std::pair<uint32_t, uint32_t>> run_matcher(const MultiMatcher& m, const std::string& text) {
    std::vector<Hit> hits;
    m.find(text.data(), text.size(), hits);
    std::vector<std::pair<uint32_t, uint32_t>> out;
    for (const Hit& h : hits) out.push_back({h.pos, h.literal});
    // positions must come out ordered
    for (size_t i = 1; i < out.size(); ++i) {
        if (out[i].first < out[i - 1].first) {
            check(false, "matcher output ordered by position");
            break;
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

void test_matcher_random() {
    std::mt19937 rng(12345);
    const std::string alphabet = "abcAB \n0_-\xC3\xA9:[";
    const bool avx2 = fastlog::kernel::cpu_supports_avx2();
    for (int round = 0; round < 400; ++round) {
        std::string text(static_cast<size_t>(rng() % 3000), ' ');
        for (char& c : text) c = alphabet[rng() % alphabet.size()];
        std::vector<Literal> lits;
        const size_t n = 1 + rng() % (round % 10 == 0 ? 60 : 12);
        for (size_t i = 0; i < n; ++i) {
            Literal l;
            const size_t len = 1 + rng() % (round % 3 == 0 ? 3 : 9);
            for (size_t k = 0; k < len; ++k) l.text += alphabet[rng() % alphabet.size()];
            l.case_sensitive = rng() % 2;
            lits.push_back(l);
        }
        const auto expect = naive_find(text, lits);
        MultiMatcher m;
        m.build(lits);
        m.set_force_scalar(true);
        const auto scalar = run_matcher(m, text);
        check(scalar == expect, "matcher scalar == naive, round " + std::to_string(round));
        if (avx2) {
            m.set_force_scalar(false);
            const auto simd = run_matcher(m, text);
            check(simd == expect, "matcher avx2 == naive, round " + std::to_string(round));
        }
    }
}

void test_matcher_basic() {
    MultiMatcher m;
    m.build({{"ERROR", false, 0}, {"Warn", true, 1}, {"x", false, 2}});
    std::vector<Hit> hits;
    const std::string t = "an error, a Warn, a warn, X marks the spot";
    m.find(t.data(), t.size(), hits);
    int errors = 0, warns = 0, xs = 0;
    for (const Hit& h : hits) {
        errors += h.literal == 0;
        warns += h.literal == 1;
        xs += h.literal == 2;
    }
    check_eq(errors, 1, "case-insensitive literal found");
    check_eq(warns, 1, "case-sensitive literal only in exact case");
    check_eq(xs, 1, "one-byte literal");
}

// ---------------------------------------------------------------------------
// Classification
// ---------------------------------------------------------------------------

Result inspect_text(const std::string& text, const Options& o = {}) {
    Query q(o);
    ChunkInspector ci(q, text.size());
    ci.feed(text.data(), text.size(), 0);
    ci.finish();
    return ChunkInspector::merge({std::move(ci.result())}, UINT64_MAX, 1000);
}

Level level_of(const std::string& line) {
    const Result r = inspect_text(line + "\n");
    for (int i = 0; i < kLevelCount; ++i) {
        if (r.level_lines[i]) return static_cast<Level>(i);
    }
    return Level::None;
}

void test_levels() {
    struct Case {
        const char* line;
        Level level;
    };
    const Case cases[] = {
        {"2024-01-01 12:00:00 ERROR something broke", Level::Error},
        {"081109 203518 143 INFO dfs.DataNode$DataXceiver: Receiving block", Level::Info},
        {"[Sun Dec 04 04:47:44 2005] [error] mod_jk child workerEnv in error state 6", Level::Error},
        {"level=warn msg=\"disk almost full\"", Level::Warning},
        {"{\"time\":\"12:00\",\"level\":\"debug\",\"msg\":\"cache hit\"}", Level::Debug},
        {"main.c:10:5: error: expected ';' before '}' token", Level::Error},
        {"2024-01-01 10:00:00, Info                  CBS    Loaded servicing stack", Level::Info},
        {"for more info see the manual", Level::None},
        {"Connection refused by host", Level::Error},
        {"WARNING: low memory", Level::Warning},
        {"retrying in 5 seconds", Level::Warning},
        {"Processed 10 files with no error", Level::None},
        {"INFO request failed but was retried", Level::Info},
        {"java.lang.NullPointerException at Foo.bar(Foo.java:10)", Level::Error},
        {"BLOCK* NameSystem.delete: blk_1 is added to invalidSet", Level::None},
        {"FATAL out of memory", Level::Fatal},
        {"<crit> kernel: disk failure", Level::Fatal},
        {"E/AndroidRuntime: crash", Level::Error},
        {"just a plain line", Level::None},
        {"Trace: entering function", Level::Trace},
    };
    for (const Case& c : cases) {
        check_eq(static_cast<int>(level_of(c.line)), static_cast<int>(c.level), std::string("level of: ") + c.line);
    }
}

void test_selection() {
    const std::string text =
        "INFO disk ok\n"
        "ERROR disk full\n"
        "WARN Disk slow\n"
        "ERROR network down\n"
        "debug diskette\n";
    Options o;
    o.search = {"disk"};
    Result r = inspect_text(text, o);
    check_eq(r.selected, uint64_t(4), "smart case: 'disk' matches Disk and diskette too");
    o.whole_word = true;
    r = inspect_text(text, o);
    check_eq(r.selected, uint64_t(3), "whole word excludes diskette");
    o.min_level = Level::Error;
    r = inspect_text(text, o);
    check_eq(r.selected, uint64_t(1), "search AND level");
    check(r.matches.size() == 1 && r.matches[0].line == 2, "match line number");
    o = {};
    o.search = {"Disk"};
    r = inspect_text(text, o);
    check_eq(r.selected, uint64_t(1), "smart case: capital letter makes it case-sensitive");
    o = {};
    o.min_level = Level::Warning;
    o.exclude = {"network"};
    r = inspect_text(text, o);
    check_eq(r.selected, uint64_t(2), "warnings and errors minus excluded");
    o = {};
    o.all_lines = true;
    o.max_stored = 2;
    r = inspect_text(text, o);
    check_eq(r.selected, uint64_t(5), "all lines selected");
    check_eq(r.matches.size(), size_t(2), "max_stored caps stored matches");
    check_eq(r.lines, uint64_t(5), "line count");
}

void test_groups() {
    std::string text;
    for (int i = 0; i < 50; ++i) {
        text += "081109 2035" + std::to_string(10 + i) + " 143 WARN dfs.DataNode: Got exception while serving blk_-" +
                std::to_string(1000 + i * 7) + " to /10.0.0." + std::to_string(i) + ":\n";
        if (i % 10 == 0) text += "081109 203600 12 ERROR dfs.FSNamesystem: lost block blk_" + std::to_string(i) + "\n";
    }
    const Result r = inspect_text(text);
    check(r.groups.size() == 2, "two groups");
    if (r.groups.size() == 2) {
        check_eq(r.groups[0].count, uint64_t(50), "group count");
        check_eq(r.groups[0].pattern, std::string("WARN dfs.DataNode: Got exception while serving blk_# to /#.#.#.#:"),
                 "group pattern");
        check_eq(r.groups[0].first_line, uint64_t(1), "group first line");
        check_eq(r.groups[1].count, uint64_t(5), "second group count");
        check(r.groups[1].level == Level::Error, "second group level");
    }
    check_eq(r.errors(), uint64_t(5), "errors()");
    check_eq(r.warnings(), uint64_t(50), "warnings()");
}

// ---------------------------------------------------------------------------
// Streaming / chunk invariance
// ---------------------------------------------------------------------------

bool same_result(const Result& a, const Result& b) {
    if (a.lines != b.lines || a.level_lines != b.level_lines || a.keyword_lines != b.keyword_lines ||
        a.selected != b.selected || a.lines_with_level_field != b.lines_with_level_field ||
        a.matches.size() != b.matches.size() || a.groups.size() != b.groups.size() ||
        a.pos_errors != b.pos_errors || a.pos_warnings != b.pos_warnings || a.pos_unit != b.pos_unit) {
        return false;
    }
    for (size_t i = 0; i < a.matches.size(); ++i) {
        const Match &x = a.matches[i], &y = b.matches[i];
        if (x.line != y.line || x.offset != y.offset || x.length != y.length || x.level != y.level || x.flags != y.flags)
            return false;
    }
    for (size_t i = 0; i < a.groups.size(); ++i) {
        if (a.groups[i].pattern != b.groups[i].pattern || a.groups[i].count != b.groups[i].count ||
            a.groups[i].first_line != b.groups[i].first_line)
            return false;
    }
    return true;
}

std::string random_log(std::mt19937& rng, size_t lines) {
    static const char* const parts[] = {"INFO", "ERROR", "warn", "[error]", "level=debug", "exception", "failed",
                                        "retry", "disk", "Disk", "no error", "timed out", "x", "  ", "\t",
                                        "blk_123", "10.0.0.1:50", "\xC3\xA4", "critical", "TRACE"};
    std::string s;
    for (size_t i = 0; i < lines; ++i) {
        const size_t words = rng() % 12;
        for (size_t w = 0; w < words; ++w) {
            s += parts[rng() % (sizeof(parts) / sizeof(parts[0]))];
            s += ' ';
        }
        if (rng() % 50 == 0) s += std::string(rng() % 5000, 'z'); // long line
        s += (rng() % 4 == 0) ? "\r\n" : "\n";
    }
    if (rng() % 2) s += "ERROR last line without newline";
    return s;
}

void test_streaming_invariance() {
    std::mt19937 rng(777);
    for (int round = 0; round < 60; ++round) {
        const std::string text = random_log(rng, 300 + rng() % 400);
        Options o;
        o.search = {"disk", "10.0"};
        o.exclude = {"x "};
        o.min_level = round % 2 ? Level::Warning : Level::None;
        Query q(o);

        ChunkInspector whole(q, text.size());
        whole.feed(text.data(), text.size(), 0);
        whole.finish();
        const Result expect = ChunkInspector::merge({std::move(whole.result())}, UINT64_MAX, 1000);

        // Random block sizes (including 1-byte blocks and blocks that end
        // inside CRLF).
        ChunkInspector pieces(q, text.size());
        for (size_t off = 0; off < text.size();) {
            const size_t n = std::min(text.size() - off, static_cast<size_t>(1 + rng() % (round % 5 == 0 ? 7 : 900)));
            pieces.feed(text.data() + off, n, off);
            off += n;
        }
        pieces.finish();
        const Result streamed = ChunkInspector::merge({std::move(pieces.result())}, UINT64_MAX, 1000);
        check(same_result(expect, streamed), "streamed == whole, round " + std::to_string(round));

        // Split into newline-aligned chunks, inspected separately and merged.
        std::vector<size_t> cuts = {0};
        for (int c = 0; c < 3; ++c) {
            size_t at = rng() % text.size();
            const size_t nl = text.find('\n', at);
            if (nl != std::string::npos) cuts.push_back(nl + 1);
        }
        cuts.push_back(text.size());
        std::sort(cuts.begin(), cuts.end());
        cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
        std::vector<Result> parts;
        for (size_t i = 0; i + 1 < cuts.size(); ++i) {
            ChunkInspector ci(q, text.size());
            // Like the analyzer: the lines before the chunk set up the entry
            // (a chunk may start inside a stack trace).
            if (cuts[i] > 0) ci.seed(text.data(), cuts[i], true);
            ci.feed(text.data() + cuts[i], cuts[i + 1] - cuts[i], cuts[i]);
            ci.finish();
            parts.push_back(std::move(ci.result()));
        }
        const Result merged = ChunkInspector::merge(std::move(parts), UINT64_MAX, 1000);
        check(same_result(expect, merged), "chunked == whole, round " + std::to_string(round));
    }
}

// ---------------------------------------------------------------------------
// LineReader
// ---------------------------------------------------------------------------

void test_line_reader() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "fastlog_test_inspect";
    fs::create_directories(dir);

    {
        const fs::path p = dir / "crlf.txt";
        std::ofstream(p, std::ios::binary) << "first\r\nsecond\n\nfourth \xE9t\xE9";
        LineReader rd;
        check(rd.open(p, SourceEncoding::Utf8, 0), "open");
        check_eq(rd.text_at(0), std::string("first"), "CR stripped");
        const uint64_t l2 = rd.next_line_start(0);
        check_eq(l2, uint64_t(7), "next line start");
        check_eq(rd.text_at(l2), std::string("second"), "second line");
        const uint64_t l3 = rd.next_line_start(l2);
        check_eq(rd.text_at(l3), std::string(), "empty line");
        const uint64_t l4 = rd.next_line_start(l3);
        check_eq(rd.next_line_start(l4), LineReader::kNone, "no line after the last");
        check_eq(rd.prev_line_start(l4), l3, "prev of 4 is 3");
        check_eq(rd.prev_line_start(l2), uint64_t(0), "prev of 2 is 1");
        check_eq(rd.prev_line_start(0), LineReader::kNone, "nothing before line 1");
        LineReader lat;
        lat.open(p, SourceEncoding::EightBit, 0);
        check_eq(lat.text_at(l4), std::string("fourth \xC3\xA9t\xC3\xA9"), "Windows-1252 converted to UTF-8");
        bool tr = false;
        check_eq(rd.text_at(l2, 3, &tr), std::string("sec"), "truncated text");
        check(tr, "truncated flag");
    }
    {
        const fs::path p = dir / "utf16.txt";
        // BOM, "hi\r\n", "üx" + surrogate pair (U+1F600), "\n", "end"
        const unsigned char bytes[] = {0xFF, 0xFE, 'h', 0, 'i', 0, '\r', 0, '\n', 0, 0xFC, 0, 'x', 0,
                                       0x3D, 0xD8, 0x00, 0xDE, '\n', 0, 'e', 0, 'n', 0, 'd', 0};
        std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
        LineReader rd;
        check(rd.open(p, SourceEncoding::Utf16LE, 2), "open utf16");
        check_eq(rd.text_at(2), std::string("hi"), "utf16 line 1");
        const uint64_t l2 = rd.next_line_start(2);
        check_eq(l2, uint64_t(10), "utf16 next line");
        check_eq(rd.text_at(l2), std::string("\xC3\xBCx\xF0\x9F\x98\x80"), "utf16 decode with surrogates");
        const uint64_t l3 = rd.next_line_start(l2);
        check_eq(rd.text_at(l3), std::string("end"), "utf16 last line");
        check_eq(rd.prev_line_start(l3), l2, "utf16 prev");
        check_eq(rd.prev_line_start(l2), uint64_t(2), "utf16 prev to data start");
    }
    {
        // UTF-16 inspection: offsets point at file bytes.
        const std::string u8 = "INFO ok\nERROR bad\n";
        std::string u16;
        for (char c : u8) {
            u16 += c;
            u16 += '\0';
        }
        Options o;
        o.min_level = Level::Error;
        Query q(o);
        ChunkInspector ci(q, u16.size());
        ci.feed_utf16(reinterpret_cast<const unsigned char*>(u16.data()), u16.size(), false, 0);
        ci.finish();
        const Result r = ChunkInspector::merge({std::move(ci.result())}, UINT64_MAX, 10);
        check(r.matches.size() == 1 && r.matches[0].offset == 16 && r.matches[0].line == 2, "utf16 match offset");
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}

} // namespace

int main() {
    test_matcher_basic();
    test_matcher_random();
    test_levels();
    test_selection();
    test_groups();
    test_streaming_invariance();
    test_line_reader();
    std::fprintf(stderr, "%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
