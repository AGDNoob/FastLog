// Self-contained test executable for FastLog's kernel layer. Deliberately
// not using a test framework (gtest etc.) -- this is a small CLI tool, and
// a few hundred lines of straightforward assertions are easier to audit
// than a new dependency.
//
// Grows across phases:
//   Scalar kernel checked against hand-computed expected values
//            (it has no other kernel to be diffed against yet).
//   Sse2/avx2 kernels diffed against the scalar oracle, for every
//            corpus case, and split into every chunk count in {1,2,3,7,64}
//            (test_kernels_agree_with_oracle). IMPORTANT LIMITATION found
//            during the kernel rewrite: calling avx2::scan_range directly, in a tight
//            loop, from within this same small binary is exactly the
//            condition under which the compiler is free to inline the
//            whole thing away -- which is exactly what hid a real,
//            reproducible crash (see avx2.hpp's detail::flush_accumulators
//            doc comment) that only manifested through a genuine
//            non-inlined call crossing the Windows x64 ABI boundary, i.e.
//            the way the real fastlog.exe actually calls it. This file's
//            checks are necessary but demonstrably NOT sufficient on their
//            own; see tests/cli_regression.cpp for the end-to-end
//            real-binary check that actually caught that bug.
//   ThreadPool-level tests (parallel_for correctness, exception
//            propagation, chunk-count-independence end to end).
//
// Run via `ctest` (registered in CMakeLists.txt) or directly.

#include "../src/kernel/avx2.hpp"
#include "../src/kernel/chunking.hpp"
#include "../src/kernel/dispatch.hpp"
#include "../src/kernel/scalar.hpp"
#include "../src/kernel/sse2.hpp"
#include "corpus.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool cond, const std::string& what) {
    ++g_checks;
    if (!cond) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

template <class T>
void check_eq(const T& actual, const T& expected, const std::string& what) {
    ++g_checks;
    if (!(actual == expected)) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s (actual=%llu expected=%llu)\n", what.c_str(),
                     static_cast<unsigned long long>(actual), static_cast<unsigned long long>(expected));
    }
}

using fastlog::kernel::ScanResult;
namespace scalar = fastlog::kernel::scalar;
namespace sse2 = fastlog::kernel::sse2;
namespace avx2 = fastlog::kernel::avx2;
using scalar::scan_range; // the default/unqualified oracle used throughout the tests

// ---------------------------------------------------------------------
// Hand-computed expected values for the scalar oracle itself.
// These are the ground truth everything else (SSE2, AVX2, chunked
// multi-threaded scans) gets checked against later, so they are worked
// out by hand here rather than derived from any code under test.
// ---------------------------------------------------------------------

void test_scalar_basic_cases() {
    {
        // "a,b;c:d=e\tf|g h\n" -- one line, one of each delimiter, LF ending.
        std::string s = "a,b;c:d=e\tf|g h\n";
        ScanResult r = scan_range(s.data(), s.size());
        check_eq(r.lines, uint64_t{1}, "basic: lines");
        check_eq(r.lf_count, uint64_t{1}, "basic: lf_count");
        check_eq(r.crlf_count, uint64_t{0}, "basic: crlf_count");
        check_eq(r.delimiters[0], uint64_t{1}, "basic: comma");
        check_eq(r.delimiters[1], uint64_t{1}, "basic: semicolon");
        check_eq(r.delimiters[2], uint64_t{1}, "basic: colon");
        check_eq(r.delimiters[3], uint64_t{1}, "basic: equals");
        check_eq(r.delimiters[4], uint64_t{1}, "basic: tab");
        check_eq(r.delimiters[5], uint64_t{1}, "basic: pipe");
        check_eq(r.delimiters[6], uint64_t{1}, "basic: space");
        check_eq(r.non_ascii_chars, uint64_t{0}, "basic: non_ascii");
        check_eq(r.ascii_chars, static_cast<uint64_t>(s.size()), "basic: ascii_chars == length");
        check_eq(r.tail_len, uint64_t{0}, "basic: no tail (ends with \\n)");
        check_eq(r.empty_lines, uint64_t{0}, "basic: no empty lines");
    }
    {
        // Empty input: nothing at all.
        ScanResult r = scan_range("", 0);
        check_eq(r.lines, uint64_t{0}, "empty: lines");
        check_eq(r.tail_len, uint64_t{0}, "empty: tail_len");
    }
    {
        // No trailing newline: "ab\ncd" -> 1 closed line ("ab"), tail "cd".
        std::string s = "ab\ncd";
        ScanResult r = scan_range(s.data(), s.size());
        check_eq(r.lines, uint64_t{1}, "no_trailing_nl: closed lines");
        check_eq(r.line_length_sum, uint64_t{2}, "no_trailing_nl: sum (only 'ab')");
        check_eq(r.tail_len, uint64_t{2}, "no_trailing_nl: tail 'cd'");
    }
    {
        // CRLF: "a\r\nbb\r\n" -> two lines, lengths 1 and 2, both CRLF.
        std::string s = "a\r\nbb\r\n";
        ScanResult r = scan_range(s.data(), s.size());
        check_eq(r.lines, uint64_t{2}, "crlf: lines");
        check_eq(r.crlf_count, uint64_t{2}, "crlf: crlf_count");
        check_eq(r.lf_count, uint64_t{0}, "crlf: lf_count");
        check_eq(r.line_length_sum, uint64_t{3}, "crlf: sum excludes \\r");
        check_eq(r.max_line_length, uint64_t{2}, "crlf: max excludes \\r");
    }
    {
        // Lone CR with no '\n' at all: must NOT be treated as a line
        // ending or as CRLF -- it's just a regular byte in one long
        // unterminated line.
        std::string s = "a\rb\rc";
        ScanResult r = scan_range(s.data(), s.size());
        check_eq(r.lines, uint64_t{0}, "lone_cr: no closed lines");
        check_eq(r.crlf_count, uint64_t{0}, "lone_cr: crlf_count");
        check_eq(r.lf_count, uint64_t{0}, "lone_cr: lf_count");
        check_eq(r.tail_len, static_cast<uint64_t>(s.size()), "lone_cr: whole thing is the tail");
    }
    {
        // All-empty-lines: "\n\n\n" -> 3 closed lines, all length 0.
        std::string s = "\n\n\n";
        ScanResult r = scan_range(s.data(), s.size());
        check_eq(r.lines, uint64_t{3}, "all_empty: lines");
        check_eq(r.empty_lines, uint64_t{3}, "all_empty: empty_lines");
        check_eq(r.line_length_sum, uint64_t{0}, "all_empty: sum");
        check_eq(r.max_line_length, uint64_t{0}, "all_empty: max");
    }
    {
        // Non-ASCII: 2-byte 'e-acute' (U+00E9, 0xC3 0xA9) plus ASCII.
        std::string s = "a\xC3\xA9z\n"; // 'a', 0xC3, 0xA9, 'z', '\n' = 5 bytes
        ScanResult r = scan_range(s.data(), s.size());
        check_eq(r.non_ascii_chars, uint64_t{2}, "non_ascii: two high bytes");
        check_eq(r.ascii_chars, uint64_t{3}, "non_ascii: 'a','z','\\n' are ascii");
        check_eq(r.line_length_sum, uint64_t{4}, "non_ascii: line length in bytes");
    }
    {
        // Regression check at the oracle level: a byte of exactly 0xFF
        // (the maximum possible byte value) and 0x80 (the boundary of
        // non-ASCII) must both be counted as non-ASCII. The historical
        // bug (signed cmpgt_epi8(v, 127)) could never be true for ANY
        // byte value, so this is the single most important assertion in
        // the whole suite.
        std::string s;
        s += static_cast<char>(0xFF);
        s += static_cast<char>(0x80);
        s += static_cast<char>(0x7F); // still ASCII (127)
        s += '\n';
        ScanResult r = scan_range(s.data(), s.size());
        check_eq(r.non_ascii_chars, uint64_t{2}, "b1: 0xFF and 0x80 are non-ascii, 0x7F is not");
    }
}

// ---------------------------------------------------------------------
// Chunking: compute_chunk_bounds must always produce
// monotonically non-decreasing offsets that partition [0,size), and
// splitting a buffer into any number of newline-snapped chunks and
// merging the per-chunk scans must reproduce the single-shot scan
// exactly. This alone doesn't need SSE2/AVX2 to exist -- it is a property
// of chunking + the scalar kernel, so it is tested on its own,
// independent of the thread pool.
// ---------------------------------------------------------------------

using ScanFn = ScanResult (*)(const char*, size_t) noexcept;

// Shared by the scalar-only chunking tests below AND the cross-kernel
// differential tests: splits `s` into up to `max_chunks` newline-snapped
// pieces, scans each with `fn`, merges them, and folds in the file's one
// possible unterminated final line -- exactly what Analyzer::analyze_file
// does in analyzer.cpp, reimplemented here (deliberately not shared code)
// so a bug in analyzer.cpp's own merge/tail-fold logic can't silently
// cancel out against an identical bug in the test.
ScanResult scan_via_chunks(const std::string& s, size_t max_chunks, ScanFn fn) {
    auto bounds = fastlog::kernel::compute_chunk_bounds(s.data(), s.size(), max_chunks);
    ScanResult merged;
    size_t last_nonempty_tail = 0;
    for (size_t i = 0; i + 1 < bounds.size(); ++i) {
        size_t start = bounds[i], end = bounds[i + 1];
        if (end <= start) continue;
        ScanResult part = fn(s.data() + start, end - start);
        merged.merge(part);
        last_nonempty_tail = part.tail_len; // last non-empty chunk wins (see analyzer.cpp)
    }
    merged.tail_len = last_nonempty_tail;
    if (merged.tail_len > 0) {
        merged.lines++;
        merged.line_length_sum += merged.tail_len;
        if (merged.tail_len > merged.max_line_length) merged.max_line_length = merged.tail_len;
    }
    return merged;
}

ScanResult scan_whole_with_tail(const std::string& s, ScanFn fn) {
    ScanResult r = fn(s.data(), s.size());
    if (r.tail_len > 0) {
        r.lines++;
        r.line_length_sum += r.tail_len;
        if (r.tail_len > r.max_line_length) r.max_line_length = r.tail_len;
    }
    return r;
}

void test_chunking_bounds_invariants() {
    auto corpus = fastlog::test::build_corpus();
    const size_t chunk_counts[] = {1, 2, 3, 7, 64};

    for (const auto& c : corpus) {
        for (size_t k : chunk_counts) {
            auto bounds = fastlog::kernel::compute_chunk_bounds(c.data.data(), c.data.size(), k);
            check(bounds.size() == k + 1, "chunking " + c.name + " k=" + std::to_string(k) + ": bounds.size()");
            check(bounds.front() == 0, "chunking " + c.name + " k=" + std::to_string(k) + ": starts at 0");
            check(bounds.back() == c.data.size(), "chunking " + c.name + " k=" + std::to_string(k) + ": ends at size");
            for (size_t i = 0; i + 1 < bounds.size(); ++i) {
                check(bounds[i] <= bounds[i + 1],
                      "chunking " + c.name + " k=" + std::to_string(k) + ": monotonic at " + std::to_string(i));
                // Every non-empty chunk boundary (except the very end)
                // must sit right after a '\n', so no chunk starts in the
                // middle of a line.
                size_t s = bounds[i];
                if (i > 0 && s > 0 && s < c.data.size()) {
                    check(c.data[s - 1] == '\n',
                          "chunking " + c.name + " k=" + std::to_string(k) + ": boundary " + std::to_string(i) +
                              " follows a newline");
                }
            }
        }
    }
}

void test_chunked_matches_single_shot() {
    auto corpus = fastlog::test::build_corpus();
    const size_t chunk_counts[] = {1, 2, 3, 7, 64};

    for (const auto& c : corpus) {
        ScanResult expected = scan_whole_with_tail(c.data, scalar::scan_range);
        for (size_t k : chunk_counts) {
            ScanResult actual = scan_via_chunks(c.data, k, scalar::scan_range);
            check(actual == expected, "chunked==single-shot: " + c.name + " k=" + std::to_string(k));
        }
    }
}

// ---------------------------------------------------------------------
// The actual point of the scalar oracle. Every corpus case, at
// every chunk count in {1,2,3,7,64}, must produce BIT-IDENTICAL results
// across scalar, SSE2 and AVX2. This is the test that would have caught
// the non-ASCII bug immediately (a signed-vs-unsigned SIMD compare bug is invisible to
// "does it compile" and easy to miss by inspection, but glares out the
// moment SSE2/AVX2 output is compared byte-for-byte against a
// deliberately naive oracle).
//
// AVX2 support is checked at runtime (fastlog::kernel::cpu_supports_avx2)
// rather than assumed: the AVX2 kernel is always compiled in (GCC's
// per-function target attribute allows that on any x86-64 target), but
// actually calling it on a CPU that lacks AVX2 would be a genuine illegal
// instruction, not a test failure. SSE2 is checked too, even though it is effectively always
// present on x86-64, for the same reason: no kernel is ever invoked
// without confirming this machine can run it first.
// ---------------------------------------------------------------------

void test_kernels_agree_with_oracle() {
    auto corpus = fastlog::test::build_corpus();
    const size_t chunk_counts[] = {1, 2, 3, 7, 64};

    bool has_sse2 = fastlog::kernel::cpu_supports_sse2();
    bool has_avx2 = fastlog::kernel::cpu_supports_avx2();

    struct { const char* name; ScanFn fn; bool available; } kernels[] = {
        {"sse2", sse2::scan_range, has_sse2},
        {"avx2", avx2::scan_range, has_avx2},
    };

    for (const auto& c : corpus) {
        ScanResult oracle = scan_whole_with_tail(c.data, scalar::scan_range);
        for (const auto& kern : kernels) {
            if (!kern.available) {
                // Documented, not silently skipped: if this ever fires in
                // CI it means the SSE2/AVX2 path went completely
                // unverified on that run.
                std::fprintf(stderr, "SKIP: %s not supported on this CPU, skipping %s checks\n", kern.name,
                             kern.name);
                continue;
            }
            ScanResult whole = scan_whole_with_tail(c.data, kern.fn);
            check(whole == oracle, std::string(kern.name) + "==scalar (whole buffer): " + c.name);
            for (size_t k : chunk_counts) {
                ScanResult chunked = scan_via_chunks(c.data, k, kern.fn);
                check(chunked == oracle,
                      std::string(kern.name) + "==scalar (k=" + std::to_string(k) + "): " + c.name);
            }
        }
    }
}

} // namespace

int main() {
    test_scalar_basic_cases();
    test_chunking_bounds_invariants();
    test_chunked_matches_single_shot();
    test_kernels_agree_with_oracle();

    std::fprintf(stderr, "%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
