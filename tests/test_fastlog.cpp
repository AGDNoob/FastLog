// Self-contained test executable for FastLog's kernel layer and thread
// pool. Deliberately not using a test framework -- a few hundred lines of
// straightforward assertions are easier to audit than a new dependency.
//
// What is covered:
//   - The scalar kernel against hand-computed expected values (it is the
//     oracle everything else is compared with).
//   - Strict UTF-8 validation and UTF-16 scanning, hand-computed.
//   - Streaming: feeding a buffer in arbitrary pieces (1 byte, odd sizes,
//     exactly the SIMD widths +-1, ...) must give the same result as one
//     call -- this is what the block-wise file reading relies on.
//   - Chunking: newline-snapped chunk bounds are a partition, and merged
//     per-chunk results equal the single-shot result.
//   - SSE2/AVX2 bit-identical to scalar for every corpus case, whole,
//     streamed and chunked.
//   - ThreadPool: every index runs exactly once, nesting works,
//     exceptions propagate to the right caller.
//
// IMPORTANT LIMITATION: calling avx2::scan directly from this small binary
// lets the compiler inline everything, which once hid a real crash that
// only happened through a genuine non-inlined call (see avx2.hpp's
// flush_accumulators comment). tests/cli_regression.cpp runs the real
// fastlog executable to cover that.

#include "../src/kernel/avx2.hpp"
#include "../src/kernel/chunking.hpp"
#include "../src/kernel/dispatch.hpp"
#include "../src/kernel/scalar.hpp"
#include "../src/kernel/sse2.hpp"
#include "../src/kernel/utf16.hpp"
#include "../src/pool.hpp"
#include "corpus.hpp"

#include <atomic>
#include <cstdio>
#include <stdexcept>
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
using fastlog::kernel::ScanState;
namespace kernel = fastlog::kernel;

using ScanFn = void (*)(const char*, size_t, ScanResult&, ScanState&) noexcept;

ScanResult whole(ScanFn fn, const std::string& s) {
    ScanResult r;
    ScanState st;
    fn(s.data(), s.size(), r, st);
    kernel::finish(r, st);
    return r;
}

ScanResult whole(const std::string& s) { return whole(kernel::scalar::scan, s); }

// Feeds `s` to `fn` in pieces of `piece` bytes, carrying the state.
ScanResult streamed(ScanFn fn, const std::string& s, size_t piece) {
    ScanResult r;
    ScanState st;
    for (size_t off = 0; off < s.size(); off += piece) {
        size_t n = std::min(piece, s.size() - off);
        fn(s.data() + off, n, r, st);
    }
    kernel::finish(r, st);
    return r;
}

// Splits into newline-snapped chunks, scans each with a fresh state, and
// merges -- what analyzer.cpp does for large files, reimplemented here (not
// shared) so a merge bug there can't cancel out against the same bug here.
ScanResult chunked(ScanFn fn, const std::string& s, size_t max_chunks) {
    auto bounds = kernel::compute_chunk_bounds(s.data(), s.size(), max_chunks);
    ScanResult merged;
    for (size_t i = 0; i + 1 < bounds.size(); ++i) {
        if (bounds[i + 1] <= bounds[i]) continue;
        ScanResult part;
        ScanState st;
        fn(s.data() + bounds[i], static_cast<size_t>(bounds[i + 1] - bounds[i]), part, st);
        kernel::finish(part, st);
        merged.merge(part);
    }
    return merged;
}

// ---------------------------------------------------------------------
// Scalar oracle, hand-computed
// ---------------------------------------------------------------------

void test_scalar_basic_cases() {
    {
        std::string s = "a,b;c:d=e\tf|g h\n";
        ScanResult r = whole(s);
        check_eq(r.lines, uint64_t{1}, "basic: lines");
        check_eq(r.lf_count, uint64_t{1}, "basic: lf_count");
        check_eq(r.crlf_count, uint64_t{0}, "basic: crlf_count");
        for (int i = 0; i < 7; ++i) check_eq(r.delimiters[i], uint64_t{1}, "basic: delimiter " + std::to_string(i));
        check_eq(r.non_ascii_chars, uint64_t{0}, "basic: non_ascii");
        check_eq(r.ascii_chars, static_cast<uint64_t>(s.size()), "basic: ascii_chars == length");
        check_eq(r.empty_lines, uint64_t{0}, "basic: no empty lines");
        check_eq(r.line_length_sum, uint64_t{15}, "basic: length excludes \\n");
    }
    {
        ScanResult r = whole("");
        check_eq(r.lines, uint64_t{0}, "empty: lines");
    }
    {
        ScanResult r = whole("ab\ncd");
        check_eq(r.lines, uint64_t{2}, "no_trailing_nl: unterminated last line counts");
        check_eq(r.line_length_sum, uint64_t{4}, "no_trailing_nl: sum");
    }
    {
        ScanResult r = whole("a\r\nbb\r\n");
        check_eq(r.lines, uint64_t{2}, "crlf: lines");
        check_eq(r.crlf_count, uint64_t{2}, "crlf: crlf_count");
        check_eq(r.lf_count, uint64_t{0}, "crlf: lf_count");
        check_eq(r.line_length_sum, uint64_t{3}, "crlf: sum excludes \\r");
        check_eq(r.max_line_length, uint64_t{2}, "crlf: max excludes \\r");
    }
    {
        // Lone CRs are ordinary bytes inside one unterminated line.
        ScanResult r = whole("a\rb\rc");
        check_eq(r.lines, uint64_t{1}, "lone_cr: one line");
        check_eq(r.crlf_count, uint64_t{0}, "lone_cr: crlf_count");
        check_eq(r.lf_count, uint64_t{0}, "lone_cr: lf_count");
        check_eq(r.max_line_length, uint64_t{5}, "lone_cr: length");
    }
    {
        // A final line ending in a lone '\r' (no '\n' after it) has the
        // '\r' excluded, like a CRLF line.
        ScanResult r = whole("abc\ndef\r");
        check_eq(r.lines, uint64_t{2}, "cr_at_eof: lines");
        check_eq(r.max_line_length, uint64_t{3}, "cr_at_eof: '\\r' excluded");
        check_eq(r.line_length_sum, uint64_t{6}, "cr_at_eof: sum");
    }
    {
        ScanResult r = whole("\n\n\n");
        check_eq(r.lines, uint64_t{3}, "all_empty: lines");
        check_eq(r.empty_lines, uint64_t{3}, "all_empty: empty_lines");
        check_eq(r.line_length_sum, uint64_t{0}, "all_empty: sum");
    }
    {
        // 'a', U+00E9 (0xC3 0xA9), 'z', '\n'
        ScanResult r = whole("a\xC3\xA9z\n");
        check_eq(r.non_ascii_chars, uint64_t{2}, "non_ascii: two high bytes");
        check_eq(r.utf8_continuation, uint64_t{1}, "non_ascii: one continuation byte");
        check_eq(r.ascii_chars, uint64_t{3}, "non_ascii: 'a','z','\\n' are ascii");
        check_eq(r.line_length_sum, uint64_t{4}, "non_ascii: line length in bytes");
        check_eq(r.invalid_sequences, uint64_t{0}, "non_ascii: valid UTF-8");
    }
    {
        // 0xFF and 0x80 are non-ASCII, 0x7F is not.
        std::string s;
        s += static_cast<char>(0xFF);
        s += static_cast<char>(0x80);
        s += static_cast<char>(0x7F);
        s += '\n';
        ScanResult r = whole(s);
        check_eq(r.non_ascii_chars, uint64_t{2}, "b1: 0xFF and 0x80 are non-ascii, 0x7F is not");
    }
}

void test_utf8_validation() {
    struct Case { const char* name; std::string data; uint64_t invalid; };
    const Case cases[] = {
        {"2-byte", "\xC3\xA9", 0},
        {"3-byte", "\xE6\x96\x87", 0},
        {"4-byte emoji", "\xF0\x9F\x98\x80", 0},
        {"max code point U+10FFFF", "\xF4\x8F\xBF\xBF", 0},
        {"overlong C0 80", "\xC0\x80", 2},           // C0 invalid lead, 80 stray continuation
        {"overlong E0 80 80", "\xE0\x80\x80", 3},    // E0 then 80 outside A0..BF -> 1, then two strays
        {"surrogate ED A0 80", "\xED\xA0\x80", 3},
        {"above U+10FFFF F4 90", "\xF4\x90\x80\x80", 4},
        {"F5 lead", "\xF5\x80", 2},
        {"stray continuation", "a\x80z", 1},
        {"truncated at EOF", "ab\xE6\x96", 1},
        {"truncated by newline", "\xE6\x96\nok", 1},
        {"latin-1 cafe", "caf\xE9 x", 1},             // E9 starts a 3-byte seq, ' ' breaks it
    };
    const std::string pad(100, 'x'); // pushes the case into the SIMD block loop
    struct { const char* name; ScanFn fn; bool available; } kernels[] = {
        {"scalar", kernel::scalar::scan, true},
#if FASTLOG_X86
        {"sse2", kernel::sse2::scan, kernel::cpu_supports_sse2()},
        {"avx2", kernel::avx2::scan, kernel::cpu_supports_avx2()},
#endif
    };
    for (const auto& c : cases) {
        ScanResult r = whole(c.data);
        check_eq(r.invalid_sequences, c.invalid, std::string("utf8: ") + c.name);
        for (const auto& k : kernels) {
            if (!k.available) continue;
            ScanResult rk = whole(k.fn, pad + c.data + pad);
            check_eq(rk.invalid_sequences, c.invalid, std::string("utf8 in SIMD block (") + k.name + "): " + c.name);
        }
    }

    // A sequence started at the very end of one piece and broken at the
    // very start of the next. The bytes in memory right before the second
    // piece are deliberately a valid-looking lead (0xE1): a kernel that
    // looked at memory before the piece instead of its carried state would
    // accept "E1 80 80" and miss all three errors of "E0 | 80 80".
    for (const auto& k : kernels) {
        if (!k.available) continue;
        std::string p1 = std::string(70, 'x') + "\xE0";
        std::string p2 = std::string("\x80\x80") + std::string(100, 'y');
        std::vector<char> buf(63, 'z'); // ...'z' 'z' E1 | 80 80 'y' looks like a valid "E1 80 80"
        buf.push_back(static_cast<char>(0xE1));
        buf.insert(buf.end(), p2.begin(), p2.end());
        ScanResult r;
        ScanState st;
        k.fn(p1.data(), p1.size(), r, st);
        k.fn(buf.data() + 64, p2.size(), r, st);
        kernel::finish(r, st);
        check_eq(r.invalid_sequences, uint64_t{3}, std::string("utf8 piece boundary (") + k.name + ")");
    }
}

void test_utf16() {
    auto scan16 = [](const std::string& s, bool be, size_t piece) {
        ScanResult r;
        kernel::utf16::State st;
        for (size_t off = 0; off < s.size(); off += piece) {
            size_t n = std::min(piece, s.size() - off);
            kernel::utf16::scan(reinterpret_cast<const unsigned char*>(s.data()) + off, n, be, r, st);
        }
        kernel::utf16::finish(r, st);
        return r;
    };
    // "hi,\r\n" then "x" U+1F600 (D83D DE00) "\n", then unpaired low DC00 + "z" (no final newline)
    std::string le = std::string("h\0i\0,\0\r\0\n\0x\0\x3D\xD8\x00\xDE\n\0\x00\xDCz\0", 22);
    std::string be;
    for (size_t i = 0; i + 1 < le.size(); i += 2) { be += le[i + 1]; be += le[i]; }

    for (size_t piece : {size_t{1}, size_t{2}, size_t{3}, size_t{5}, size_t{64}}) {
        for (bool is_be : {false, true}) {
            const std::string tag = std::string("utf16 ") + (is_be ? "be" : "le") + " piece=" + std::to_string(piece);
            ScanResult r = scan16(is_be ? be : le, is_be, piece);
            check_eq(r.lines, uint64_t{3}, tag + ": lines");
            check_eq(r.crlf_count, uint64_t{1}, tag + ": crlf");
            check_eq(r.lf_count, uint64_t{1}, tag + ": lf");
            check_eq(r.max_line_length, uint64_t{3}, tag + ": max (chars)");
            check_eq(r.line_length_sum, uint64_t{3 + 2 + 2}, tag + ": sum (surrogate pair = 1 char)");
            check_eq(r.delimiters[0], uint64_t{1}, tag + ": comma");
            check_eq(r.non_ascii_chars, uint64_t{2}, tag + ": non-ascii code points");
            check_eq(r.invalid_sequences, uint64_t{1}, tag + ": unpaired low surrogate");
        }
    }
    // Odd byte count: dangling byte is invalid.
    ScanResult odd = scan16(std::string("a\0b", 3), false, 64);
    check_eq(odd.invalid_sequences, uint64_t{1}, "utf16: odd trailing byte");
}

// ---------------------------------------------------------------------
// Chunking
// ---------------------------------------------------------------------

void test_chunking_bounds_invariants() {
    auto corpus = fastlog::test::build_corpus();
    const size_t chunk_counts[] = {1, 2, 3, 7, 64};

    for (const auto& c : corpus) {
        for (size_t k : chunk_counts) {
            const std::string tag = "chunking " + c.name + " k=" + std::to_string(k);
            auto bounds = kernel::compute_chunk_bounds(c.data.data(), c.data.size(), k);
            check(bounds.size() == k + 1, tag + ": bounds.size()");
            check(bounds.front() == 0, tag + ": starts at 0");
            check(bounds.back() == c.data.size(), tag + ": ends at size");
            for (size_t i = 0; i + 1 < bounds.size(); ++i) {
                check(bounds[i] <= bounds[i + 1], tag + ": monotonic at " + std::to_string(i));
                uint64_t s = bounds[i];
                if (i > 0 && s > 0 && s < c.data.size()) {
                    check(c.data[s - 1] == '\n', tag + ": boundary " + std::to_string(i) + " follows a newline");
                }
            }
        }
    }
}

// ---------------------------------------------------------------------
// Every kernel, every way of feeding it, against the scalar oracle
// ---------------------------------------------------------------------

void test_kernels_agree_with_oracle() {
    auto corpus = fastlog::test::build_corpus();
    const size_t chunk_counts[] = {1, 2, 3, 7, 64};
    // Piece sizes around every SIMD width, plus tiny and block-sized ones.
    const size_t pieces[] = {1, 2, 3, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 1000, 4096, 65536};

    struct { const char* name; ScanFn fn; bool available; } kernels[] = {
        {"scalar", kernel::scalar::scan, true},
#if FASTLOG_X86
        {"sse2", kernel::sse2::scan, kernel::cpu_supports_sse2()},
        {"avx2", kernel::avx2::scan, kernel::cpu_supports_avx2()},
#endif
    };

    for (const auto& c : corpus) {
        const ScanResult oracle = whole(c.data);
        for (const auto& k : kernels) {
            if (!k.available) {
                std::fprintf(stderr, "SKIP: %s not supported on this CPU\n", k.name);
                continue;
            }
            const std::string tag = std::string(k.name) + " " + c.name;
            check(whole(k.fn, c.data) == oracle, tag + ": whole buffer");
            for (size_t n : chunk_counts) {
                check(chunked(k.fn, c.data, n) == oracle, tag + ": chunks=" + std::to_string(n));
            }
            // Streaming over multi-MB cases with 1-byte pieces is slow
            // and adds nothing the small piece sizes don't already cover.
            for (size_t p : pieces) {
                if (c.data.size() > (1u << 20) && p < 4096) continue;
                check(streamed(k.fn, c.data, p) == oracle, tag + ": piece=" + std::to_string(p));
            }
        }
    }
}

// Randomized: arbitrary bytes (newlines, CRs, delimiters, valid and broken
// UTF-8) fed in random piece sizes -- catches carry-state bugs the
// hand-written corpus might miss.
void test_randomized_streaming() {
    uint64_t seed = 0x9E3779B97F4A7C15ull;
    auto rnd = [&]() { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
    const char alphabet[] = "ab ,;:=\t|\r\n\r\n\xC3\xA9\xE6\x96\x87\xF0\x9F\x98\x80\x80\xFF\xC0";
    const size_t alpha_len = sizeof(alphabet) - 1;

    struct { const char* name; ScanFn fn; bool available; } kernels[] = {
#if FASTLOG_X86
        {"sse2", kernel::sse2::scan, kernel::cpu_supports_sse2()},
        {"avx2", kernel::avx2::scan, kernel::cpu_supports_avx2()},
#endif
    };
    for (int iter = 0; iter < 300; ++iter) {
        std::string s(rnd() % 3000, '\0');
        for (auto& ch : s) ch = alphabet[rnd() % alpha_len];
        const ScanResult oracle = whole(s);
        for (const auto& k : kernels) {
            if (!k.available) continue;
            ScanResult r;
            ScanState st;
            for (size_t off = 0; off < s.size();) {
                size_t n = std::min<size_t>(1 + rnd() % 200, s.size() - off);
                k.fn(s.data() + off, n, r, st);
                off += n;
            }
            kernel::finish(r, st);
            check(r == oracle, std::string("random ") + k.name + " iter=" + std::to_string(iter));
        }
    }
}

// Mostly VALID UTF-8 (so the SIMD validator's fast path is taken), with
// every class of error sprinkled in at random offsets, fed in random piece
// sizes. Each piece is copied into its OWN buffer preceded by garbage --
// exactly like the real program, which reuses one read buffer per block --
// so a kernel that peeks at bytes before the start of a piece (instead of
// using its carried state) reads garbage here and gets caught.
void test_randomized_utf8_streaming() {
    uint64_t seed = 0xD1B54A32D192ED03ull;
    auto rnd = [&]() { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
    const std::vector<std::string> valid = {
        "a", "log ", "key=value", ",", ";", "\t", "|", "\n", "\r\n", "  ",
        "\xC3\xA4", "\xC3\xB6", "\xC3\x9F", "\xE2\x82\xAC", "\xE6\x97\xA5\xE6\x9C\xAC", "\xED\x9F\xBF",
        "\xEE\x80\x80", "\xF0\x9F\x98\x80", "\xF4\x8F\xBF\xBF", "\xE0\xA0\x80", "\xF0\x90\x80\x80",
    };
    const std::vector<std::string> invalid = {
        "\xED\xA0\x80",     // surrogate
        "\xE0\x80\x80",     // overlong 3-byte
        "\xC0\xAF",         // overlong 2-byte
        "\xF0\x80\x80\x80", // overlong 4-byte
        "\xF4\x90\x80\x80", // > U+10FFFF
        "\xF5\x80",         // invalid lead
        "\x80",             // stray continuation
        "\xE6\x96",         // truncated (followed by whatever comes next)
        "\xC3",             // truncated 2-byte
    };

    struct { const char* name; ScanFn fn; bool available; } kernels[] = {
#if FASTLOG_X86
        {"sse2", kernel::sse2::scan, kernel::cpu_supports_sse2()},
        {"avx2", kernel::avx2::scan, kernel::cpu_supports_avx2()},
#endif
    };
    for (int iter = 0; iter < 400; ++iter) {
        std::string s;
        const size_t target = rnd() % 6000;
        const unsigned error_rate = 1 + static_cast<unsigned>(rnd() % 400); // 1 in N tokens
        while (s.size() < target) {
            s += (rnd() % error_rate == 0) ? invalid[rnd() % invalid.size()] : valid[rnd() % valid.size()];
        }
        const ScanResult oracle = whole(s);
        for (const auto& k : kernels) {
            if (!k.available) continue;
            ScanResult r;
            ScanState st;
            for (size_t off = 0; off < s.size();) {
                const size_t n = std::min<size_t>(1 + rnd() % 300, s.size() - off);
                std::vector<char> buf(64 + n);
                for (size_t g = 0; g < 64; ++g) buf[g] = static_cast<char>(0xE0 | (rnd() & 0x1F)); // garbage leads
                std::copy(s.data() + off, s.data() + off + n, buf.data() + 64);
                k.fn(buf.data() + 64, n, r, st);
                off += n;
            }
            kernel::finish(r, st);
            check(r == oracle, std::string("random utf8 ") + k.name + " iter=" + std::to_string(iter));
        }
    }
}

// ---------------------------------------------------------------------
// ThreadPool
// ---------------------------------------------------------------------

void test_thread_pool() {
    for (unsigned threads : {1u, 2u, 7u}) {
        fastlog::ThreadPool pool(threads);
        const std::string tag = "pool(" + std::to_string(threads) + ")";

        for (size_t count : {size_t{0}, size_t{1}, size_t{2}, size_t{1000}}) {
            std::vector<std::atomic<int>> hits(count);
            pool.parallel_for(count, [&](size_t i) { hits[i]++; });
            bool all_once = true;
            for (auto& h : hits) all_once &= (h.load() == 1);
            check(all_once, tag + ": every index exactly once, count=" + std::to_string(count));
        }

        // Nested parallel_for from inside a task must not deadlock.
        std::atomic<int> inner_total{0};
        pool.parallel_for(8, [&](size_t) { pool.parallel_for(8, [&](size_t) { inner_total++; }); });
        check_eq(inner_total.load(), 64, tag + ": nested parallel_for");

        // An exception reaches the caller of ITS batch, after all tasks ran.
        std::atomic<int> ran{0};
        bool caught = false;
        try {
            pool.parallel_for(50, [&](size_t i) {
                ran++;
                if (i == 17) throw std::runtime_error("boom");
            });
        } catch (const std::runtime_error&) {
            caught = true;
        }
        check(caught, tag + ": exception propagated");
        check_eq(ran.load(), 50, tag + ": siblings still ran");

        // ...and does not leak into the next, unrelated batch.
        bool leaked = false;
        try {
            pool.parallel_for(10, [](size_t) {});
        } catch (...) {
            leaked = true;
        }
        check(!leaked, tag + ": no exception leaks into the next batch");

        // An inner batch's exception is caught inside the task; the outer
        // batch must complete without seeing it.
        bool outer_threw = false;
        try {
            pool.parallel_for(4, [&](size_t) {
                try {
                    pool.parallel_for(4, [](size_t j) { if (j == 2) throw std::runtime_error("inner"); });
                } catch (const std::runtime_error&) {
                }
            });
        } catch (...) {
            outer_threw = true;
        }
        check(!outer_threw, tag + ": inner batch error stays in inner batch");
    }
}

} // namespace

int main() {
    test_scalar_basic_cases();
    test_utf8_validation();
    test_utf16();
    test_chunking_bounds_invariants();
    test_kernels_agree_with_oracle();
    test_randomized_streaming();
    test_randomized_utf8_streaming();
    test_thread_pool();

    std::fprintf(stderr, "%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
