#pragma once

// own regex engine: thompson NFA over utf-8 bytes as a lazy DFA, linear time,
// no catastrophic patterns. no backrefs/lookaround. (?i) folds ascii only.
// ^ $ = line start/end. lines get prefiltered by required() literals first
// supports: . [abc] [^a-z] [[:digit:]] \d \w \s \D \W \S * + ? {n,m}
//   ( ) (?: ) (?i) | ^ $ \b \B \A \z \xHH \x{HHHH} \uHHHH

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace fastlog::inspect {

class Regex {
public:
    bool compile(std::string_view pattern, bool ignore_case, std::string& error);

    const std::string& pattern() const noexcept { return pattern_; }
    // every match contains one of these. empty = no idea (\d+), run every line
    const std::vector<std::string>& required() const noexcept { return required_; }
    bool required_case_sensitive() const noexcept { return !icase_lits_; }
    // "BLK_" for "(?i)blk_\d+". upper-cased if not case sensitive
    const std::string& prefix() const noexcept { return prefix_; }
    bool prefix_case_sensitive() const noexcept { return !prefix_icase_; }

    enum Op : uint8_t { kRange, kSplit, kJmp, kMatch, kBol, kEol, kWordB, kNotWordB };
    struct Inst {
        Op op;
        uint8_t lo = 0, hi = 0;
        uint32_t x = 0, y = 0; // both branches for kSplit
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

// has a DFA cache -> one per thread
class RegexSearcher {
public:
    explicit RegexSearcher(const Regex& re);
    ~RegexSearcher();
    RegexSearcher(const RegexSearcher&) = delete;
    RegexSearcher& operator=(const RegexSearcher&) = delete;

    bool matches(const char* p, size_t n);
    bool matches_at(const char* p, size_t n, size_t pos);
    // leftmost-longest, empty matches count (b == e)
    bool find(const char* p, size_t n, size_t from, size_t* b, size_t* e);

private:
    struct Dfa;
    const Regex& re_;
    std::unique_ptr<Dfa> search_, anchored_;
};

} // namespace fastlog::inspect
