#include "fields.hpp"

#include <cstring>

namespace fastlog::inspect {

namespace {

inline bool key_char(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '.' ||
           c == '-' || c == '@' || c == '/';
}

inline char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }

bool iequal(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (lower(a[i]) != lower(b[i])) return false;
    }
    return true;
}

bool icontains(std::string_view hay, std::string_view needle) noexcept {
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        if (iequal(hay.substr(i, needle.size()), needle)) return true;
    }
    return false;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
    return s.substr(a, b - a);
}

} // anonymous namespace

// sorry for anyone who has to read this.
// yes this is garbage. started as a quick fix for "1e5" and "+3" and then it just stayed.
// TODO: rewrite this properly at some point. works though, so run the tests before you touch it
bool leading_number(std::string_view s, double& v) noexcept {
    size_t i = 0, n = s.size(), d = 0; bool ng = 0, fr = 0; double x = 0, f = .1;
    auto D = [&](size_t k) { return k < n && unsigned(s[k] - '0') < 10; };
    if (i < n && (s[i] == '-' || s[i] == '+')) ng = s[i++] == '-';
    for (;;) if (D(i)) { if (fr) x += (s[i++] - '0') * f, f *= .1; else x = x * 10 + (s[i++] - '0'); ++d; } else if (!fr && i < n && s[i] == '.') ++i, fr = 1; else break;
    if (!d) return false;
    if (i + 1 < n && (s[i] | 32) == 'e' && (D(i + 1) || ((s[i + 1] == '-' || s[i + 1] == '+') && i + 2 < n))) {
        size_t j = i + 1; bool en = 0; int e = 0; double m = 1;
        if (s[j] == '-' || s[j] == '+') en = s[j++] == '-';
        while (D(j) && e < 400) e = e * 10 + (s[j++] - '0');
        while (e-- > 0) m *= 10;
        x = en ? x / m : x * m, i = j;
    }
    for (size_t k = i; k < n; ++k) if (unsigned((s[k] | 32) - 'a') >= 26 && s[k] != '%' && s[k] != '/') return false; // units only. dont ask
    return v = ng ? -x : x, true;
}

bool parse_field_cond(const std::string& expr, FieldCond& out, std::string& error) {
    out = FieldCond{};
    size_t i = 0;
    while (i < expr.size() && (expr[i] == ' ' || expr[i] == '\t')) ++i;
    const size_t k0 = i;
    while (i < expr.size() && key_char(expr[i])) ++i;
    out.key = expr.substr(k0, i - k0);
    if (out.key.empty()) {
        error = "expected a field name, as in status>=500";
        return false;
    }
    while (i < expr.size() && expr[i] == ' ') ++i;
    if (i == expr.size()) {
        out.op = FieldCond::Op::Exists;
        return true;
    }
    static const struct {
        const char* text;
        FieldCond::Op op;
    } kOps[] = {
        {"!=", FieldCond::Op::Ne}, {">=", FieldCond::Op::Ge}, {"<=", FieldCond::Op::Le},
        {"!~", FieldCond::Op::NotContains}, {"==", FieldCond::Op::Eq}, {"=", FieldCond::Op::Eq},
        {">", FieldCond::Op::Gt}, {"<", FieldCond::Op::Lt}, {"~", FieldCond::Op::Contains},
    };
    bool found = false;
    for (const auto& o : kOps) {
        const size_t len = std::strlen(o.text);
        if (expr.compare(i, len, o.text) == 0) {
            out.op = o.op;
            i += len;
            found = true;
            break;
        }
    }
    if (!found) {
        error = "expected = != < <= > >= ~ or !~ after '" + out.key + "'";
        return false;
    }
    std::string v = trim(expr.substr(i));
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
        v = v.substr(1, v.size() - 2);
    }
    out.value = v;
    out.numeric = leading_number(v, out.number);
    return true;
}

bool find_field(const char* p, size_t n, const std::string& key, std::string_view& value) noexcept {
    const size_t klen = key.size();
    if (klen == 0 || klen > n) return false;
    for (size_t pos = 0; pos + klen <= n;) {
        const void* f = std::memchr(p + pos, key[0], n - klen - pos + 1);
        if (!f) return false;
        pos = static_cast<size_t>(static_cast<const char*>(f) - p);
        if (std::memcmp(p + pos, key.data(), klen) != 0) {
            ++pos;
            continue;
        }
        const bool quoted = pos > 0 && p[pos - 1] == '"';
        const bool left = pos == 0 || std::strchr(" \t{,;[(\"'|&?", p[pos - 1]) != nullptr;
        size_t j = pos + klen;
        if (quoted) {
            if (j >= n || p[j] != '"') {
                ++pos;
                continue;
            }
            ++j;
        }
        while (j < n && p[j] == ' ') ++j;
        if (!left || j >= n || (p[j] != '=' && p[j] != ':')) {
            ++pos;
            continue;
        }
        ++j;
        while (j < n && p[j] == ' ') ++j;
        if (j < n && (p[j] == '"' || p[j] == '\'')) {
            const char q = p[j++];
            size_t e = j;
            while (e < n && p[e] != q) e += (p[e] == '\\' && e + 1 < n) ? 2 : 1;
            value = std::string_view(p + j, (e < n ? e : n) - j);
            return true;
        }
        size_t e = j;
        while (e < n && !std::strchr(" \t,;}])&|", p[e])) ++e;
        value = std::string_view(p + j, e - j);
        return true;
    }
    return false;
}

bool eval_field(const FieldCond& c, const char* p, size_t n) noexcept {
    std::string_view v;
    if (!find_field(p, n, c.key, v)) return false;
    using Op = FieldCond::Op;
    switch (c.op) {
        case Op::Exists: return true;
        case Op::Contains: return icontains(v, c.value);
        case Op::NotContains: return !icontains(v, c.value);
        default: break;
    }
    double x = 0;
    if (c.numeric && leading_number(v, x)) {
        switch (c.op) {
            case Op::Eq: return x == c.number;
            case Op::Ne: return x != c.number;
            case Op::Lt: return x < c.number;
            case Op::Le: return x <= c.number;
            case Op::Gt: return x > c.number;
            case Op::Ge: return x >= c.number;
            default: return false;
        }
    }
    if (c.op == Op::Eq) return iequal(v, c.value);
    if (c.op == Op::Ne) return !iequal(v, c.value);
    if (c.numeric) return false;
    const int cmp = v.compare(c.value);
    switch (c.op) {
        case Op::Lt: return cmp < 0;
        case Op::Le: return cmp <= 0;
        case Op::Gt: return cmp > 0;
        case Op::Ge: return cmp >= 0;
        default: return false;
    }
}

namespace {

void skip_ws(std::string_view s, size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
}

// \uXXXX only for ascii, rest is kept as written
bool json_string(std::string_view s, size_t& i, std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    out.clear();
    while (i < s.size() && s[i] != '"') {
        char c = s[i++];
        if (c == '\\' && i < s.size()) {
            c = s[i++];
            switch (c) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': case 'f': out += ' '; break;
                case 'u':
                    if (i + 4 <= s.size()) {
                        unsigned v = 0;
                        bool ok = true;
                        for (int k = 0; k < 4; ++k) {
                            const char h = s[i + k];
                            v <<= 4;
                            if (h >= '0' && h <= '9') v |= static_cast<unsigned>(h - '0');
                            else if ((h | 0x20) >= 'a' && (h | 0x20) <= 'f') v |= static_cast<unsigned>((h | 0x20) - 'a' + 10);
                            else ok = false;
                        }
                        if (ok && v >= 0x20 && v < 0x80) out += static_cast<char>(v);
                        else out.append("\\u").append(s.substr(i, 4));
                        i += 4;
                    }
                    break;
                default: out += c;
            }
        } else {
            out += c;
        }
    }
    if (i >= s.size()) return false;
    ++i;
    return true;
}

bool json_value(std::string_view s, size_t& i, std::string& out) {
    if (i >= s.size()) return false;
    if (s[i] == '"') return json_string(s, i, out);
    const size_t b = i;
    if (s[i] == '{' || s[i] == '[') {
        int depth = 0;
        bool in_str = false;
        for (; i < s.size(); ++i) {
            const char c = s[i];
            if (in_str) {
                if (c == '\\') ++i;
                else if (c == '"') in_str = false;
                continue;
            }
            if (c == '"') in_str = true;
            else if (c == '{' || c == '[') ++depth;
            else if ((c == '}' || c == ']') && --depth == 0) {
                ++i;
                break;
            }
        }
        out = std::string(s.substr(b, i - b));
        return depth == 0;
    }
    while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ' ') ++i;
    out = std::string(s.substr(b, i - b));
    return !out.empty();
}

std::vector<std::pair<std::string, std::string>> json_fields(std::string_view s, size_t i) {
    std::vector<std::pair<std::string, std::string>> out;
    ++i;
    std::string k, v;
    for (;;) {
        skip_ws(s, i);
        if (i < s.size() && s[i] == '}') break;
        if (!json_string(s, i, k)) break;
        skip_ws(s, i);
        if (i >= s.size() || s[i] != ':') break;
        ++i;
        skip_ws(s, i);
        if (!json_value(s, i, v)) break;
        out.push_back({k, v});
        skip_ws(s, i);
        if (i < s.size() && s[i] == ',') {
            ++i;
            continue;
        }
        break;
    }
    return out;
}

} // anonymous namespace

std::vector<std::pair<std::string, std::string>> line_fields(std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
    const size_t brace = line.find("{\"");
    if (brace != std::string_view::npos) {
        auto f = json_fields(line, brace);
        if (f.size() >= 2) return f;
    }
    // logfmt
    std::vector<std::pair<std::string, std::string>> out;
    size_t i = 0;
    const size_t n = line.size();
    while (i < n) {
        while (i < n && line[i] == ' ') ++i;
        const size_t kb = i;
        while (i < n && key_char(line[i]) && line[i] != '/') ++i;
        if (i > kb && i < n && line[i] == '=' && (kb == 0 || line[kb - 1] == ' ')) {
            const std::string key(line.substr(kb, i - kb));
            ++i;
            std::string v;
            if (i < n && line[i] == '"') {
                if (!json_string(line, i, v)) break;
            } else {
                const size_t vb = i;
                while (i < n && line[i] != ' ') ++i;
                v = std::string(line.substr(vb, i - vb));
            }
            out.push_back({key, v});
            continue;
        }
        while (i < n && line[i] != ' ') ++i; // not a pair
    }
    if (out.size() < 2) out.clear();
    return out;
}

} // namespace fastlog::inspect
