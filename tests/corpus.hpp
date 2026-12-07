#pragma once

// In-memory edge-case corpus shared by all FastLog kernel/CLI tests.
// Everything is generated at runtime (no binary fixtures checked into
// git) so the corpus is trivially portable and diffable.

#include <cstdint>
#include <string>
#include <vector>

namespace fastlog::test {

struct CorpusCase {
    std::string name;
    std::string data;
};

inline std::string repeat(const std::string& unit, size_t times) {
    std::string out;
    out.reserve(unit.size() * times);
    for (size_t i = 0; i < times; ++i) out += unit;
    return out;
}

// Builds the shared edge-case corpus:
// empty file; 1 byte; no trailing newline; CRLF-only; LF-only; a lone CR
// with no newlines at all; all-empty-lines; non-ASCII UTF-8; UTF-8 BOM;
// UTF-16 LE/BE BOM; every SIMD tail remainder (lengths 32n+1..32n+31);
// exact 32/64 byte blocks; a file above the 4MB parallel-split threshold;
// a multi-MB file that is a single line (no newlines at all); a file
// ending in a lone '\r' with no trailing '\n'; and one huge line embedded
// inside an otherwise ordinary small file (stresses chunk-boundary
// snapping around a line much longer than a nominal chunk).
inline std::vector<CorpusCase> build_corpus() {
    std::vector<CorpusCase> cases;

    cases.push_back({"empty", ""});
    cases.push_back({"one_byte_no_newline", "a"});
    cases.push_back({"one_newline_only", "\n"});
    cases.push_back({"no_trailing_newline", "abc\ndef\nghi"});
    cases.push_back({"crlf_only", "a\r\nb\r\nc\r\n"});
    cases.push_back({"lf_only", "a\nb\nc\n"});
    cases.push_back({"lone_cr_no_newlines", "a\rb\rc"});               // '\r' with no '\n' anywhere
    cases.push_back({"trailing_lone_cr", "abc\ndef\rghi"});             // ends without '\n'; last "line" contains a bare \r
    cases.push_back({"all_empty_lines", "\n\n\n\n\n"});
    cases.push_back({"mixed_delimiters", "a,b;c:d=e\tf|g h\n1,2;3:4=5\t6|7 8\n"});
    cases.push_back({"non_ascii_utf8", "caf\xC3\xA9 \xC3\x9F \xE6\x96\x87\xE5\xAD\x97\nascii line\n"});
    cases.push_back({"utf8_bom", std::string("\xEF\xBB\xBF") + "hello\nworld\n"});
    // NOTE: these use the explicit-length std::string constructor, not
    // operator+ with a C-string literal -- the content contains embedded
    // NUL bytes (every other byte of ASCII-range UTF-16), which a NUL
    // terminated (const char*) construction/concatenation would silently
    // truncate at the first \0.
    cases.push_back({"utf16_le_bom", std::string("\xFF\xFEh\0e\0l\0l\0o\0", 12)});
    cases.push_back({"utf16_be_bom", std::string("\xFE\xFF\0h\0e\0l\0l\0o", 12)});

    // Exact SIMD block widths and every possible tail remainder for both
    // the 32-byte (AVX2) and 16-byte (SSE2) block sizes: lengths 32*2+1 .. 32*2+31,
    // plus the exact block sizes themselves.
    {
        std::string base;
        for (int i = 0; i < 200; ++i) base += static_cast<char>('a' + (i % 26));
        for (size_t extra = 1; extra <= 31; ++extra) {
            std::string s = base.substr(0, 64 + extra);
            // Sprinkle newlines every ~10 bytes so line-stats logic is
            // exercised too, not just the delimiter counters.
            for (size_t i = 9; i < s.size(); i += 10) s[i] = '\n';
            cases.push_back({"tail_len_" + std::to_string(64 + extra), s});
        }
        cases.push_back({"exact_32", base.substr(0, 32)});
        cases.push_back({"exact_64", base.substr(0, 64)});
    }

    // Large file: above the 4 MiB parallel-split threshold, ordinary short
    // lines with a mix of delimiters and a few non-ASCII bytes.
    {
        std::string unit = "12345,ERROR;host:key=value\tend|ok caf\xC3\xA9\n"; // has one non-ascii char
        size_t times = (5 * 1024 * 1024) / unit.size() + 1;
        cases.push_back({"large_5mb_multiline", repeat(unit, times)});
    }

    // Large file that is a single line: no newlines anywhere. Exercises
    // the "no newline found in remainder" branch of compute_chunk_bounds
    // for every requested boundary at once.
    {
        std::string s(5 * 1024 * 1024, 'x');
        cases.push_back({"large_5mb_one_line", s});
    }

    // One huge line (3 MiB) embedded between ordinary short lines, inside
    // a file just over the parallel-split threshold. A naive chunker that
    // ignores line boundaries would slice through the middle of this
    // line; compute_chunk_bounds must snap around it.
    {
        std::string s = "short line one\nshort line two\n";
        s += std::string(3 * 1024 * 1024, 'y');
        s += "\nshort line three\nshort line four\n";
        // Pad with ordinary lines so the file clears the 4 MiB threshold.
        std::string filler = "filler,line;with:some=delimiters\n";
        while (s.size() < 5 * 1024 * 1024) s += filler;
        cases.push_back({"huge_line_embedded", s});
    }

    // Every byte a delimiter, for well over 255 SIMD iterations: the SIMD
    // kernels count in uint8 vector lanes and must flush them before they
    // wrap. Ordinary text never puts the same delimiter in the same lane
    // often enough to expose a missing or late flush; this does.
    {
        std::string s = repeat(" ", 100000) + "\n" + repeat(",;", 50000) + "\n" + repeat("\t|=:", 30000);
        cases.push_back({"dense_delimiters", s});
    }

    // Non-ASCII-heavy UTF-8 (every character multi-byte), plus one broken
    // sequence in the middle, long enough for many SIMD blocks.
    {
        std::string s = repeat("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E \xC3\xA4\xC3\xB6\xC3\xBC \xF0\x9F\x98\x80\n", 3000);
        s.insert(s.size() / 2, "\xE6\x97"); // truncated 3-byte sequence
        cases.push_back({"utf8_heavy_with_error", s});
    }

    return cases;
}

} // namespace fastlog::test
