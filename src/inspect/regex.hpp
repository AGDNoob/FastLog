#pragma once

// Regular expressions for --regex and the GUI's regex mode.
//
// Patterns compile to a Thompson NFA over UTF-8 bytes, which is run as a
// lazily built DFA: no backtracking, so every pattern runs in time linear
// in the line length (no "catastrophic" patterns). Supported:
//
//   literals, .  [abc] [^a-z] [[:digit:]]  \d \w \s \D \W \S
//   * + ? {n} {n,} {n,m} (a trailing ? for lazy is accepted and ignored)
//   ( )  (?: )  (?i) (?i: )  |  ^ $ \b \B \A \z
//   \t \n \r \xHH \x{HHHH} \uHHHH, any other punctuation escaped
//
// No backreferences or lookaround. Case-insensitive matching folds ASCII
// letters only. ^ and $ are the start and end of the line.
//
// Lines are searched only after a fast literal prefilter: required()
// returns strings of which every match contains at least one (from
// "connection (refused|reset)" -> "connection "), and the multi-literal
// matcher finds those first.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace fastlog::inspect {

class Regex {
public:
    // Returns false and sets `error` on a syntax error.
    bool compile(std::string_view pattern, bool ignore_case, std::string& error);

    const std::string& pattern() const noexcept { return pattern_; }
    // Every match contains at least one of these strings. Empty if no
    // such set is known (e.g. "\d+"): then every line must be run.
    const std::vector<std::string>& required() const noexcept { return required_; }
    // True if required() strings must match case-sensitively.
    bool required_case_sensitive() const noexcept { return !icase_lits_; }
    // Text every match starts with ("BLK_" for "(?i)blk_\d+"), may be
    // empty. If prefix_case_sensitive() is false, ASCII letters match in
    // either case (they are stored upper-cased).
    const std::string& prefix() const noexcept { return prefix_; }
    bool prefix_case_sensitive() const noexcept { return !prefix_icase_; }

    enum Op : uint8_t { kRange, kSplit, kJmp, kMatch, kBol, kEol, kWordB, kNotWordB };
    struct Inst {
        Op op;
        uint8_t lo = 0, hi = 0; // kRange
        uint32_t x = 0, y = 0;  // next (kRange, kJmp, asserts); both branches (kSplit)
    };
    const std::vector<Inst>& program() const noexcept { return prog_; }
    bool uses_word_asserts() const noexcept { return word_asserts_; }

private:
    std::string pattern_;
    std::vector<Inst> prog_;
    std::vector<std::string> required_;
    std::string prefix_;
    bool prefix_icase_ = false;
    bool icase_lits_ = false;
    bool word_asserts_ = false;
};

// Runs one Regex. Keeps a DFA cache, so: one per thread.
class RegexSearcher {
public:
    explicit RegexSearcher(const Regex& re);
    ~RegexSearcher();
    RegexSearcher(const RegexSearcher&) = delete;
    RegexSearcher& operator=(const RegexSearcher&) = delete;

    // Is there a match anywhere in [p, p + n)?
    bool matches(const char* p, size_t n);
    // Is there a match starting exactly at `pos`?
    bool matches_at(const char* p, size_t n, size_t pos);
    // Leftmost-longest match starting at or after `from`: [*b, *e).
    // Empty matches are reported too (b == e).
    bool find(const char* p, size_t n, size_t from, size_t* b, size_t* e);

private:
    struct Dfa;
    const Regex& re_;
    std::unique_ptr<Dfa> search_, anchored_;
};

} // namespace fastlog::inspect
