#include "regex.hpp"

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace fastlog::inspect {

namespace {

using CpRanges = std::vector<std::pair<uint32_t, uint32_t>>;
using ByteSeq = std::vector<std::pair<uint8_t, uint8_t>>;

constexpr uint32_t kMaxCp = 0x10FFFF;
constexpr size_t kMaxProgram = 250000;
constexpr int kMaxRepeat = 1000;

bool word_byte(unsigned char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
}

struct Node {
    enum Kind { Empty, Bytes, Cat, Alt, Rep, Assert } kind = Empty;
    std::vector<ByteSeq> seqs; // Bytes: alternatives
    std::vector<Node> kids;
    int min = 0, max = -1;     // Rep; max -1 = unbounded
    Regex::Op assert_op = Regex::kBol;
    bool literal = false;      // Bytes matching exactly `lit`
    bool lit_icase = false;    // ... with ASCII letters in either case
    std::string lit;           // upper-cased if lit_icase
};

void normalize(CpRanges& r) {
    std::sort(r.begin(), r.end());
    CpRanges out;
    for (const auto& x : r) {
        if (!out.empty() && x.first <= out.back().second + 1) {
            out.back().second = std::max(out.back().second, x.second);
        } else {
            out.push_back(x);
        }
    }
    r.swap(out);
}

CpRanges complement(const CpRanges& r) {
    CpRanges out;
    uint32_t next = 0;
    for (const auto& x : r) {
        if (x.first > next) out.push_back({next, x.first - 1});
        next = x.second + 1;
    }
    if (next <= kMaxCp) out.push_back({next, kMaxCp});
    return out;
}

void fold_ascii(CpRanges& r) {
    const size_t n = r.size();
    for (size_t i = 0; i < n; ++i) {
        const auto [lo, hi] = r[i];
        const uint32_t a = std::max<uint32_t>(lo, 'a'), b = std::min<uint32_t>(hi, 'z');
        if (a <= b) r.push_back({a - 32, b - 32});
        const uint32_t c = std::max<uint32_t>(lo, 'A'), d = std::min<uint32_t>(hi, 'Z');
        if (c <= d) r.push_back({c + 32, d + 32});
    }
    normalize(r);
}

int encode_utf8(uint32_t cp, uint8_t* b) {
    if (cp < 0x80) {
        b[0] = static_cast<uint8_t>(cp);
        return 1;
    }
    if (cp < 0x800) {
        b[0] = static_cast<uint8_t>(0xC0 | (cp >> 6));
        b[1] = static_cast<uint8_t>(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        b[0] = static_cast<uint8_t>(0xE0 | (cp >> 12));
        b[1] = static_cast<uint8_t>(0x80 | ((cp >> 6) & 0x3F));
        b[2] = static_cast<uint8_t>(0x80 | (cp & 0x3F));
        return 3;
    }
    b[0] = static_cast<uint8_t>(0xF0 | (cp >> 18));
    b[1] = static_cast<uint8_t>(0x80 | ((cp >> 12) & 0x3F));
    b[2] = static_cast<uint8_t>(0x80 | ((cp >> 6) & 0x3F));
    b[3] = static_cast<uint8_t>(0x80 | (cp & 0x3F));
    return 4;
}

// Code point range -> UTF-8 byte-range sequences (the usual splitting: a
// range is cut until every byte position can vary independently).
void add_utf8(uint32_t lo, uint32_t hi, std::vector<ByteSeq>& out) {
    if (lo > hi) return;
    if (lo <= 0xDFFF && hi >= 0xD800) { // no surrogates in UTF-8
        if (lo < 0xD800) add_utf8(lo, 0xD7FF, out);
        if (hi > 0xDFFF) add_utf8(0xE000, hi, out);
        return;
    }
    static const uint32_t kLenMax[] = {0x7F, 0x7FF, 0xFFFF};
    for (uint32_t m : kLenMax) {
        if (lo <= m && hi > m) {
            add_utf8(lo, m, out);
            add_utf8(m + 1, hi, out);
            return;
        }
    }
    if (hi < 0x80) {
        out.push_back({{static_cast<uint8_t>(lo), static_cast<uint8_t>(hi)}});
        return;
    }
    for (int i = 1; i < 4; ++i) {
        const uint32_t m = (1u << (6 * i)) - 1;
        if ((lo & ~m) != (hi & ~m)) {
            if ((lo & m) != 0) {
                add_utf8(lo, lo | m, out);
                add_utf8((lo | m) + 1, hi, out);
                return;
            }
            if ((hi & m) != m) {
                add_utf8(lo, (hi & ~m) - 1, out);
                add_utf8(hi & ~m, hi, out);
                return;
            }
        }
    }
    uint8_t a[4], b[4];
    const int n = encode_utf8(lo, a);
    encode_utf8(hi, b);
    ByteSeq s;
    for (int k = 0; k < n; ++k) s.push_back({a[k], b[k]});
    out.push_back(std::move(s));
}

Node class_node(CpRanges r, bool negate, bool icase) {
    normalize(r);
    if (icase) fold_ascii(r);
    if (negate) r = complement(r);
    Node n;
    n.kind = Node::Bytes;
    for (const auto& x : r) add_utf8(x.first, x.second, n.seqs);
    // Bytes of 8-bit (non-UTF-8) text: let "." and negated classes match
    // them one by one rather than not at all.
    if (negate) n.seqs.push_back({{0x80, 0xFF}});
    return n;
}

Node literal_node(uint32_t cp, bool icase) {
    Node n;
    n.kind = Node::Bytes;
    n.literal = true;
    const bool letter = (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z');
    if (icase && letter) {
        const uint8_t up = static_cast<uint8_t>(cp >= 'a' ? cp - 32 : cp);
        n.seqs = {{{up, up}}, {{static_cast<uint8_t>(up + 32), static_cast<uint8_t>(up + 32)}}};
        n.lit_icase = true;
        n.lit = std::string(1, static_cast<char>(up));
        return n;
    }
    uint8_t b[4];
    const int len = encode_utf8(cp, b);
    ByteSeq s;
    for (int k = 0; k < len; ++k) s.push_back({b[k], b[k]});
    n.seqs.push_back(std::move(s));
    n.lit.assign(reinterpret_cast<const char*>(b), static_cast<size_t>(len));
    return n;
}

class Parser {
public:
    Parser(std::string_view s, bool icase) : s_(s), icase_(icase) {}

    bool parse(Node& out, std::string& err) {
        out = alt();
        if (err_.empty() && i_ < s_.size()) err_ = "unmatched ')'";
        err = err_;
        return err_.empty();
    }
    bool any_icase() const noexcept { return any_icase_; }
    bool word_asserts() const noexcept { return word_asserts_; }

private:
    bool at(char c) const noexcept { return i_ < s_.size() && s_[i_] == c; }
    bool fail(const std::string& m) {
        if (err_.empty()) err_ = m + " at position " + std::to_string(i_ + 1);
        return false;
    }

    Node alt() {
        Node first = cat();
        if (!at('|')) return first;
        Node n;
        n.kind = Node::Alt;
        n.kids.push_back(std::move(first));
        while (err_.empty() && at('|')) {
            ++i_;
            n.kids.push_back(cat());
        }
        return n;
    }

    Node cat() {
        Node n;
        n.kind = Node::Cat;
        while (err_.empty() && i_ < s_.size() && s_[i_] != '|' && s_[i_] != ')') {
            Node r;
            if (!repeat(r)) break;
            if (r.kind != Node::Empty) n.kids.push_back(std::move(r));
        }
        if (n.kids.empty()) return Node{};
        if (n.kids.size() == 1) return std::move(n.kids[0]);
        return n;
    }

    bool number(int& v) {
        const size_t start = i_;
        long x = 0;
        while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') {
            x = x * 10 + (s_[i_] - '0');
            if (x > 100000) x = 100000;
            ++i_;
        }
        v = static_cast<int>(x);
        return i_ > start;
    }

    bool repeat(Node& out) {
        Node a;
        if (!atom(a)) return false;
        for (;;) {
            int mn = 0, mx = -1;
            if (at('*')) {
                ++i_;
            } else if (at('+')) {
                ++i_;
                mn = 1;
            } else if (at('?')) {
                ++i_;
                mx = 1;
            } else if (at('{')) {
                // "{n}", "{n,}", "{n,m}"; anything else is a literal '{'
                const size_t save = i_;
                ++i_;
                if (!number(mn)) {
                    i_ = save;
                    break;
                }
                mx = mn;
                if (at(',')) {
                    ++i_;
                    mx = -1;
                    if (!at('}') && !number(mx)) {
                        i_ = save;
                        break;
                    }
                }
                if (!at('}')) {
                    i_ = save;
                    break;
                }
                ++i_;
                if (mn > kMaxRepeat || mx > kMaxRepeat) return fail("repeat count above " + std::to_string(kMaxRepeat));
                if (mx >= 0 && mx < mn) return fail("{n,m} with m < n");
            } else {
                break;
            }
            if (at('?')) ++i_; // lazy: same set of matching lines
            else if (at('+')) return fail("possessive quantifiers are not supported");
            if (a.kind == Node::Empty || a.kind == Node::Assert) return fail("nothing to repeat");
            Node r;
            r.kind = Node::Rep;
            r.min = mn;
            r.max = mx;
            r.kids.push_back(std::move(a));
            a = std::move(r);
        }
        out = std::move(a);
        return true;
    }

    // One UTF-8 character of the pattern (invalid bytes stand for themselves).
    uint32_t next_char() {
        const auto c = static_cast<unsigned char>(s_[i_]);
        size_t len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        if (len > 1 && i_ + len <= s_.size()) {
            uint32_t cp = c & (0x3F >> (len - 1));
            bool ok = true;
            for (size_t k = 1; k < len; ++k) {
                const auto d = static_cast<unsigned char>(s_[i_ + k]);
                if ((d & 0xC0) != 0x80) ok = false;
                cp = (cp << 6) | (d & 0x3F);
            }
            if (ok && cp <= kMaxCp) {
                i_ += len;
                return cp;
            }
        }
        ++i_;
        return c;
    }

    bool hex(size_t digits, uint32_t& v) {
        v = 0;
        for (size_t k = 0; k < digits; ++k) {
            if (i_ >= s_.size()) return false;
            const char c = s_[i_];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            v = v * 16 + static_cast<uint32_t>(d);
            ++i_;
        }
        return true;
    }

    // After a backslash. Fills a class (cls_set) or a code point (cp), or
    // an assertion (only when !in_class).
    enum class Esc { Char, Class, Assert, Error };
    Esc escape(bool in_class, uint32_t& cp, CpRanges& cls, Regex::Op& op) {
        if (i_ >= s_.size()) {
            fail("trailing backslash");
            return Esc::Error;
        }
        const char c = s_[i_++];
        auto digits = [&] { cls.push_back({'0', '9'}); };
        auto words = [&] {
            cls.push_back({'0', '9'});
            cls.push_back({'A', 'Z'});
            cls.push_back({'a', 'z'});
            cls.push_back({'_', '_'});
            cls.push_back({0x80, kMaxCp});
        };
        auto spaces = [&] {
            cls.push_back({'\t', '\r'});
            cls.push_back({' ', ' '});
        };
        switch (c) {
            case 'd': digits(); return Esc::Class;
            case 'w': words(); return Esc::Class;
            case 's': spaces(); return Esc::Class;
            case 'D': digits(); normalize(cls); cls = complement(cls); return Esc::Class;
            case 'W': words(); normalize(cls); cls = complement(cls); return Esc::Class;
            case 'S': spaces(); normalize(cls); cls = complement(cls); return Esc::Class;
            case 'n': cp = '\n'; return Esc::Char;
            case 't': cp = '\t'; return Esc::Char;
            case 'r': cp = '\r'; return Esc::Char;
            case 'f': cp = '\f'; return Esc::Char;
            case 'v': cp = '\v'; return Esc::Char;
            case 'e': cp = 0x1B; return Esc::Char;
            case '0': cp = 0; return Esc::Char;
            case 'x':
                if (at('{')) {
                    ++i_;
                    cp = 0;
                    size_t n = 0;
                    uint32_t d = 0;
                    while (i_ < s_.size() && s_[i_] != '}' && n < 7) {
                        if (!hex(1, d)) break;
                        cp = cp * 16 + d;
                        ++n;
                    }
                    if (!at('}') || n == 0 || cp > kMaxCp) {
                        fail("bad \\x{...}");
                        return Esc::Error;
                    }
                    ++i_;
                    return Esc::Char;
                }
                if (!hex(2, cp)) {
                    fail("\\x needs two hex digits");
                    return Esc::Error;
                }
                return Esc::Char;
            case 'u':
                if (!hex(4, cp)) {
                    fail("\\u needs four hex digits");
                    return Esc::Error;
                }
                return Esc::Char;
            case 'b':
                if (in_class) {
                    cp = '\b';
                    return Esc::Char;
                }
                op = Regex::kWordB;
                word_asserts_ = true;
                return Esc::Assert;
            case 'B':
                if (in_class) break;
                op = Regex::kNotWordB;
                word_asserts_ = true;
                return Esc::Assert;
            case 'A':
                if (in_class) break;
                op = Regex::kBol;
                return Esc::Assert;
            case 'z':
            case 'Z':
                if (in_class) break;
                op = Regex::kEol;
                return Esc::Assert;
            default:
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
                    --i_;
                    cp = next_char();
                    return Esc::Char;
                }
                break;
        }
        --i_;
        fail(std::string("unknown escape \\") + c);
        return Esc::Error;
    }

    bool posix_class(CpRanges& r) {
        static const struct {
            const char* name;
            std::vector<std::pair<uint32_t, uint32_t>> ranges;
        } kClasses[] = {
            {"alpha", {{'A', 'Z'}, {'a', 'z'}}},
            {"digit", {{'0', '9'}}},
            {"alnum", {{'0', '9'}, {'A', 'Z'}, {'a', 'z'}}},
            {"upper", {{'A', 'Z'}}},
            {"lower", {{'a', 'z'}}},
            {"space", {{'\t', '\r'}, {' ', ' '}}},
            {"blank", {{'\t', '\t'}, {' ', ' '}}},
            {"punct", {{'!', '/'}, {':', '@'}, {'[', '`'}, {'{', '~'}}},
            {"xdigit", {{'0', '9'}, {'A', 'F'}, {'a', 'f'}}},
            {"word", {{'0', '9'}, {'A', 'Z'}, {'a', 'z'}, {'_', '_'}}},
            {"cntrl", {{0, 31}, {127, 127}}},
            {"print", {{' ', '~'}}},
            {"graph", {{'!', '~'}}},
        };
        const size_t end = s_.find(":]", i_ + 2);
        if (end == std::string_view::npos) return false;
        const std::string_view name = s_.substr(i_ + 2, end - i_ - 2);
        for (const auto& k : kClasses) {
            if (name == k.name) {
                r.insert(r.end(), k.ranges.begin(), k.ranges.end());
                i_ = end + 2;
                return true;
            }
        }
        return false;
    }

    bool bracket(Node& out) {
        ++i_; // '['
        bool negate = false;
        if (at('^')) {
            negate = true;
            ++i_;
        }
        CpRanges r;
        bool first = true;
        while (i_ < s_.size() && (s_[i_] != ']' || first)) {
            first = false;
            if (s_.substr(i_, 2) == "[:") {
                if (posix_class(r)) continue;
            }
            uint32_t lo = 0;
            if (s_[i_] == '\\') {
                ++i_;
                CpRanges cls;
                Regex::Op op{};
                const Esc e = escape(true, lo, cls, op);
                if (e == Esc::Error) return false;
                if (e == Esc::Class) {
                    r.insert(r.end(), cls.begin(), cls.end());
                    continue;
                }
            } else {
                lo = next_char();
            }
            uint32_t hi = lo;
            if (i_ + 1 < s_.size() && s_[i_] == '-' && s_[i_ + 1] != ']') {
                ++i_;
                if (s_[i_] == '\\') {
                    ++i_;
                    CpRanges cls;
                    Regex::Op op{};
                    if (escape(true, hi, cls, op) != Esc::Char) return fail("bad range in []");
                } else {
                    hi = next_char();
                }
                if (hi < lo) return fail("range out of order in []");
            }
            r.push_back({lo, hi});
        }
        if (!at(']')) return fail("missing ]");
        ++i_;
        if (!negate && r.size() == 1 && r[0].first == r[0].second) {
            out = literal_node(r[0].first, icase_);
            return true;
        }
        if (icase_) any_icase_ = true;
        out = class_node(std::move(r), negate, icase_);
        return true;
    }

    bool atom(Node& out) {
        const char c = s_[i_];
        switch (c) {
            case '(': {
                ++i_;
                const bool saved = icase_;
                if (at('?')) {
                    ++i_;
                    if (at(':')) {
                        ++i_;
                    } else if (at('P') || at('<')) {
                        if (at('P')) ++i_;
                        if (!at('<')) return fail("bad group");
                        const size_t end = s_.find('>', i_);
                        if (end == std::string_view::npos) return fail("bad group name");
                        i_ = end + 1;
                    } else {
                        // flags: (?i) or (?i:...); (?-i) turns it off
                        bool on = true, set = icase_;
                        while (i_ < s_.size() && s_[i_] != ')' && s_[i_] != ':') {
                            if (s_[i_] == '-') on = false;
                            else if (s_[i_] == 'i') set = on;
                            else if (s_[i_] != 's' && s_[i_] != 'm' && s_[i_] != 'x') return fail("unknown flag");
                            ++i_;
                        }
                        if (at(')')) { // applies to the rest of the enclosing group
                            ++i_;
                            icase_ = set;
                            if (set) any_icase_ = true;
                            out = Node{};
                            return true;
                        }
                        if (!at(':')) return fail("bad flags");
                        ++i_;
                        icase_ = set;
                        if (set) any_icase_ = true;
                    }
                }
                out = alt();
                icase_ = saved;
                if (!err_.empty()) return false;
                if (!at(')')) return fail("missing )");
                ++i_;
                return true;
            }
            case '.': {
                ++i_;
                out = class_node({{'\n', '\n'}}, true, false);
                return true;
            }
            case '[': return bracket(out);
            case '^':
            case '$':
                ++i_;
                out.kind = Node::Assert;
                out.assert_op = c == '^' ? Regex::kBol : Regex::kEol;
                return true;
            case '*':
            case '+':
            case '?': return fail("nothing to repeat");
            case '\\': {
                ++i_;
                uint32_t cp = 0;
                CpRanges cls;
                Regex::Op op{};
                switch (escape(false, cp, cls, op)) {
                    case Esc::Char: out = literal_node(cp, icase_); break;
                    case Esc::Class:
                        if (icase_) any_icase_ = true;
                        out = class_node(std::move(cls), false, icase_);
                        break;
                    case Esc::Assert:
                        out.kind = Node::Assert;
                        out.assert_op = op;
                        break;
                    case Esc::Error: return false;
                }
                if (icase_ && out.lit_icase) any_icase_ = true;
                return true;
            }
            default: {
                const uint32_t cp = next_char();
                out = literal_node(cp, icase_);
                if (out.lit_icase) any_icase_ = true;
                return true;
            }
        }
    }

    std::string_view s_;
    size_t i_ = 0;
    bool icase_;
    bool any_icase_ = false;
    bool word_asserts_ = false;
    std::string err_;
};

class Compiler {
public:
    explicit Compiler(std::vector<Regex::Inst>& p) : p_(p) {}
    bool ok() const noexcept { return p_.size() < kMaxProgram; }

    void emit(const Node& n) {
        if (!ok()) return;
        switch (n.kind) {
            case Node::Empty: break;
            case Node::Assert: push({n.assert_op, 0, 0, pc() + 1, 0}); break;
            case Node::Bytes:
                alternatives(n.seqs.size(), [&](size_t k) {
                    for (const auto& [lo, hi] : n.seqs[k]) push({Regex::kRange, lo, hi, pc() + 1, 0});
                });
                break;
            case Node::Cat:
                for (const Node& k : n.kids) emit(k);
                break;
            case Node::Alt: alternatives(n.kids.size(), [&](size_t k) { emit(n.kids[k]); }); break;
            case Node::Rep: {
                const Node& kid = n.kids[0];
                for (int k = 0; k < n.min && ok(); ++k) emit(kid);
                if (n.max < 0) {
                    const uint32_t loop = pc();
                    push({Regex::kSplit, 0, 0, loop + 1, 0});
                    emit(kid);
                    push({Regex::kJmp, 0, 0, loop, 0});
                    p_[loop].y = pc();
                } else {
                    std::vector<uint32_t> splits;
                    for (int k = n.min; k < n.max && ok(); ++k) {
                        splits.push_back(pc());
                        push({Regex::kSplit, 0, 0, pc() + 1, 0});
                        emit(kid);
                    }
                    for (uint32_t s : splits) p_[s].y = pc();
                }
                break;
            }
        }
    }

private:
    uint32_t pc() const noexcept { return static_cast<uint32_t>(p_.size()); }
    void push(Regex::Inst i) { p_.push_back(i); }

    template <class F>
    void alternatives(size_t count, F&& body) {
        if (count == 0) return;
        if (count == 1) {
            body(0);
            return;
        }
        std::vector<uint32_t> jumps;
        for (size_t k = 0; k < count && ok(); ++k) {
            if (k + 1 < count) {
                const uint32_t split = pc();
                push({Regex::kSplit, 0, 0, split + 1, 0});
                body(k);
                jumps.push_back(pc());
                push({Regex::kJmp, 0, 0, 0, 0});
                p_[split].y = pc();
            } else {
                body(k);
            }
        }
        for (uint32_t j : jumps) p_[j].x = pc();
    }

    std::vector<Regex::Inst>& p_;
};

// ---- required literals -----------------------------------------------------

using LitSet = std::vector<std::string>;

size_t score(const LitSet& s) {
    size_t m = SIZE_MAX;
    for (const auto& x : s) m = std::min(m, x.size());
    return s.empty() ? 0 : m;
}

bool better(const LitSet& a, const LitSet& b) {
    const size_t sa = score(a), sb = score(b);
    if (sa != sb) return sa > sb;
    return a.size() < b.size();
}

bool required_lits(const Node& n, LitSet& out) {
    switch (n.kind) {
        case Node::Bytes:
            if (!n.literal) return false;
            out = {n.lit};
            return true;
        case Node::Cat: {
            LitSet best;
            std::string run;
            auto flush = [&] {
                if (!run.empty() && better({run}, best)) best = {run};
                run.clear();
            };
            for (const Node& k : n.kids) {
                if (k.kind == Node::Bytes && k.literal) {
                    run += k.lit;
                    continue;
                }
                if (k.kind == Node::Assert || k.kind == Node::Empty) continue;
                flush();
                LitSet s;
                if (required_lits(k, s) && better(s, best)) best = std::move(s);
            }
            flush();
            out = std::move(best);
            return !out.empty();
        }
        case Node::Alt: {
            LitSet all;
            for (const Node& k : n.kids) {
                LitSet s;
                if (!required_lits(k, s)) return false;
                all.insert(all.end(), s.begin(), s.end());
                if (all.size() > 32) return false;
            }
            std::sort(all.begin(), all.end());
            all.erase(std::unique(all.begin(), all.end()), all.end());
            out = std::move(all);
            return !out.empty();
        }
        case Node::Rep: return n.min >= 1 && required_lits(n.kids[0], out);
        default: return false;
    }
}

} // anonymous namespace

bool Regex::compile(std::string_view pattern, bool ignore_case, std::string& error) {
    pattern_.assign(pattern.data(), pattern.size());
    prog_.clear();
    required_.clear();
    Parser parser(pattern, ignore_case);
    Node root;
    if (!parser.parse(root, error)) return false;
    Compiler c(prog_);
    c.emit(root);
    if (!c.ok()) {
        error = "pattern too large (repeat counts?)";
        return false;
    }
    prog_.push_back({kMatch, 0, 0, 0, 0});
    word_asserts_ = parser.word_asserts();
    icase_lits_ = parser.any_icase();
    LitSet req;
    if (required_lits(root, req) && score(req) >= 2) required_ = std::move(req);
    // Text every match starts with: the literal characters at the start
    // of the pattern (stops at the first class, group, repeat or assertion).
    prefix_.clear();
    prefix_icase_ = false;
    std::vector<const Node*> seq;
    if (root.kind == Node::Cat) {
        for (const Node& k : root.kids) seq.push_back(&k);
    } else {
        seq.push_back(&root);
    }
    for (const Node* k : seq) {
        if (k->kind != Node::Bytes || !k->literal || prefix_.size() >= 64) break;
        prefix_ += k->lit;
        if (k->lit_icase) prefix_icase_ = true;
    }
    return true;
}

// ===========================================================================
// Lazy DFA
// ===========================================================================

struct RegexSearcher::Dfa {
    static constexpr uint8_t kPrevWord = 1, kAtStart = 2;
    static constexpr size_t kMaxStates = 3000;

    Dfa(const Regex& re, bool anchored) : prog(re.program()), anchored(anchored) {
        bool boundary[257] = {};
        boundary[0] = true;
        for (const auto& in : prog) {
            if (in.op != Regex::kRange) continue;
            boundary[in.lo] = true;
            boundary[in.hi + 1] = true;
        }
        if (re.uses_word_asserts()) {
            for (int b : {int('0'), '9' + 1, int('A'), 'Z' + 1, int('_'), '_' + 1, int('a'), 'z' + 1, 0x80}) boundary[b] = true;
        }
        int c = -1;
        for (int b = 0; b < 256; ++b) {
            if (boundary[b]) {
                ++c;
                rep.push_back(static_cast<uint8_t>(b));
            }
            cls[b] = static_cast<uint8_t>(c);
        }
        ncls = c + 1;
        mark.assign(prog.size(), 0);
        std::memset(first, -1, sizeof(first));
        reset();
    }

    void reset() {
        states.clear();
        trans.clear();
        eof.clear();
        index.clear();
        for (int& s : starts) s = -1;
    }

    int intern(std::vector<uint32_t>&& pcs, uint8_t flags) {
        std::string key(1, static_cast<char>(flags));
        key.append(reinterpret_cast<const char*>(pcs.data()), pcs.size() * sizeof(uint32_t));
        auto it = index.find(key);
        if (it != index.end()) return it->second;
        const int id = static_cast<int>(states.size());
        states.push_back({std::move(pcs), flags});
        trans.resize(states.size() * static_cast<size_t>(ncls), -1);
        eof.push_back(-1);
        index.emplace(std::move(key), id);
        return id;
    }

    int start(bool at_start, bool prev_word) {
        const int k = (at_start ? 2 : 0) | (prev_word ? 1 : 0);
        if (starts[k] < 0) {
            std::vector<uint32_t> pcs;
            if (anchored) pcs.push_back(0);
            starts[k] = intern(std::move(pcs), static_cast<uint8_t>((at_start ? kAtStart : 0) | (prev_word ? kPrevWord : 0)));
        }
        return starts[k];
    }

    // Follows empty transitions from `pcs` (plus the start for an
    // unanchored search) given what comes next; collects the byte-consuming
    // instructions reached. Returns whether a match is reached.
    bool closure(const std::vector<uint32_t>& pcs, uint8_t flags, bool next_word, bool at_end) {
        ranges.clear();
        bool matched = false;
        ++gen;
        stack.assign(pcs.rbegin(), pcs.rend());
        if (!anchored) stack.push_back(0);
        const bool prev_word = flags & kPrevWord;
        const bool nw = !at_end && next_word;
        while (!stack.empty()) {
            const uint32_t pc = stack.back();
            stack.pop_back();
            if (mark[pc] == gen) continue;
            mark[pc] = gen;
            const Regex::Inst& in = prog[pc];
            switch (in.op) {
                case Regex::kRange: ranges.push_back(pc); break;
                case Regex::kSplit:
                    stack.push_back(in.y);
                    stack.push_back(in.x);
                    break;
                case Regex::kJmp: stack.push_back(in.x); break;
                case Regex::kMatch: matched = true; break;
                case Regex::kBol:
                    if (flags & kAtStart) stack.push_back(in.x);
                    break;
                case Regex::kEol:
                    if (at_end) stack.push_back(in.x);
                    break;
                case Regex::kWordB:
                    if (prev_word != nw) stack.push_back(in.x);
                    break;
                case Regex::kNotWordB:
                    if (prev_word == nw) stack.push_back(in.x);
                    break;
            }
        }
        return matched;
    }

    // Transition of state s on byte class c: (next state << 1) | matched.
    int step(int s, int c) {
        const int t = trans[static_cast<size_t>(s) * ncls + c];
        if (t >= 0) return t;
        if (states.size() >= kMaxStates) {
            State keep = states[static_cast<size_t>(s)];
            reset();
            s = intern(std::move(keep.pcs), keep.flags);
        }
        const uint8_t b = rep[static_cast<size_t>(c)];
        const State& st = states[static_cast<size_t>(s)];
        const bool m = closure(st.pcs, st.flags, word_byte(b), false);
        std::vector<uint32_t> next;
        for (uint32_t pc : ranges) {
            const Regex::Inst& in = prog[pc];
            if (b >= in.lo && b <= in.hi) next.push_back(in.x);
        }
        std::sort(next.begin(), next.end());
        next.erase(std::unique(next.begin(), next.end()), next.end());
        const int n = intern(std::move(next), word_byte(b) ? kPrevWord : 0);
        const int r = (n << 1) | (m ? 1 : 0);
        trans[static_cast<size_t>(s) * ncls + c] = r;
        return r;
    }

    bool at_eof(int s) {
        int8_t& e = eof[static_cast<size_t>(s)];
        if (e < 0) e = closure(states[static_cast<size_t>(s)].pcs, states[static_cast<size_t>(s)].flags, false, true) ? 1 : 0;
        return e == 1;
    }

    bool dead(int s) const { return anchored && states[static_cast<size_t>(s)].pcs.empty(); }

    // Can a match start with byte c (in this context)? Remembered per
    // context and byte; a match that is empty counts.
    bool can_start(bool at_start, bool prev_word, unsigned char c) {
        int8_t& v = first[(at_start ? 2 : 0) | (prev_word ? 1 : 0)][c];
        if (v < 0) {
            const int t = step(start(at_start, prev_word), cls[c]);
            v = ((t & 1) || !dead(t >> 1)) ? 1 : 0;
        }
        return v == 1;
    }

    struct State {
        std::vector<uint32_t> pcs;
        uint8_t flags;
    };
    const std::vector<Regex::Inst>& prog;
    bool anchored;
    uint8_t cls[256] = {};
    std::vector<uint8_t> rep;
    int ncls = 0;
    std::vector<State> states;
    std::vector<int> trans;
    std::vector<int8_t> eof;
    std::unordered_map<std::string, int> index;
    int starts[4] = {-1, -1, -1, -1};
    int8_t first[4][256];
    std::vector<uint32_t> stack, ranges, mark;
    uint32_t gen = 0;
};

RegexSearcher::RegexSearcher(const Regex& re) : re_(re) {}
RegexSearcher::~RegexSearcher() = default;

bool RegexSearcher::matches(const char* p, size_t n) {
    if (!search_) search_ = std::make_unique<Dfa>(re_, false);
    Dfa& d = *search_;
    int s = d.start(true, false);
    const auto* u = reinterpret_cast<const unsigned char*>(p);
    for (size_t i = 0; i < n; ++i) {
        const int t = d.step(s, d.cls[u[i]]);
        if (t & 1) return true;
        s = t >> 1;
    }
    return d.at_eof(s);
}

bool RegexSearcher::matches_at(const char* p, size_t n, size_t pos) {
    if (!anchored_) anchored_ = std::make_unique<Dfa>(re_, true);
    Dfa& d = *anchored_;
    const auto* u = reinterpret_cast<const unsigned char*>(p);
    int s = d.start(pos == 0, pos > 0 && word_byte(u[pos - 1]));
    for (size_t i = pos; i < n; ++i) {
        const int t = d.step(s, d.cls[u[i]]);
        if (t & 1) return true;
        s = t >> 1;
        if (d.dead(s)) return false;
    }
    return d.at_eof(s);
}

bool RegexSearcher::find(const char* p, size_t n, size_t from, size_t* b, size_t* e) {
    if (!anchored_) anchored_ = std::make_unique<Dfa>(re_, true);
    if (!search_) search_ = std::make_unique<Dfa>(re_, false);
    const auto* u = reinterpret_cast<const unsigned char*>(p);
    if (from > n) return false;
    // Where does the first match to end (at or after `from`) end? One pass
    // of the search automaton; none: done. The leftmost match starts no
    // later than that, so only starts up to there are tried.
    size_t bound = n;
    {
        Dfa& sd = *search_;
        int s = sd.start(from == 0, from > 0 && word_byte(u[from - 1]));
        size_t i = from;
        for (; i < n; ++i) {
            const int t = sd.step(s, sd.cls[u[i]]);
            if (t & 1) break;
            s = t >> 1;
        }
        if (i == n && !sd.at_eof(s)) return false;
        bound = i;
    }
    Dfa& d = *anchored_;
    for (size_t s0 = from; s0 <= bound; ++s0) {
        const bool at0 = s0 == 0, pw = s0 > 0 && word_byte(u[s0 - 1]);
        if (s0 < n && !d.can_start(at0, pw, u[s0])) continue; // no match starts with this byte
        int s = d.start(at0, pw);
        int64_t last = -1;
        size_t i = s0;
        for (; i < n; ++i) {
            const int t = d.step(s, d.cls[u[i]]);
            if (t & 1) last = static_cast<int64_t>(i);
            s = t >> 1;
            if (d.dead(s)) break;
        }
        if (i == n && d.at_eof(s)) last = static_cast<int64_t>(n);
        if (last >= 0) {
            *b = s0;
            *e = static_cast<size_t>(last);
            return true;
        }
    }
    return false;
}

} // namespace fastlog::inspect
