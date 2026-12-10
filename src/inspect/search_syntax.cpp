#include "search_syntax.hpp"

#include "fields.hpp"

namespace fastlog::inspect {

namespace {

struct Token {
    std::string text;
    bool quoted = false;
    bool negated = false; // -word, -"phrase"
    bool pipe = false;
};

std::vector<Token> tokenize(std::string_view s) {
    std::vector<Token> out;
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        const char c = s[i];
        if (c == ' ' || c == '\t') {
            ++i;
            continue;
        }
        if (c == '|') {
            Token t;
            t.pipe = true;
            out.push_back(t);
            ++i;
            continue;
        }
        Token t;
        if (c == '-' && i + 1 < n && s[i + 1] != ' ' && s[i + 1] != '|') {
            t.negated = true;
            ++i;
        }
        if (i < n && s[i] == '"') { // a phrase, up to the next quote (or the end)
            const size_t b = i + 1;
            size_t e = s.find('"', b);
            if (e == std::string_view::npos) e = n;
            t.text = std::string(s.substr(b, e - b));
            t.quoted = true;
            i = e < n ? e + 1 : n;
        } else {
            const size_t b = i;
            while (i < n && s[i] != ' ' && s[i] != '\t' && s[i] != '|') ++i;
            t.text = std::string(s.substr(b, i - b));
        }
        if (!t.text.empty()) out.push_back(std::move(t));
    }
    return out;
}

inline bool ident_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '@';
}
inline bool ident_char(char c) { return ident_start(c) || (c >= '0' && c <= '9') || c == '.' || c == '-'; }

// "status>=500", "user=alice", "msg~timeout": a key, an operator, a value.
bool looks_like_field(const std::string& s) {
    if (s.empty() || !ident_start(s[0])) return false;
    size_t i = 1;
    while (i < s.size() && ident_char(s[i])) ++i;
    if (i >= s.size()) return false;
    const char c = s[i];
    if (c != '=' && c != '!' && c != '<' && c != '>' && c != '~') return false;
    // a value must follow the operator
    size_t j = i + 1;
    if (j < s.size() && (s[j] == '=' || s[j] == '~')) ++j;
    return j < s.size();
}

} // namespace

ParsedSearch parse_search(std::string_view text, Options& o) {
    ParsedSearch r;
    // Words joined by "|" form one item with several alternatives.
    std::vector<std::vector<Token>> items;
    bool alt = false;
    for (Token& t : tokenize(text)) {
        if (t.pipe) {
            alt = !items.empty();
            continue;
        }
        if (alt) items.back().push_back(std::move(t));
        else items.push_back({std::move(t)});
        alt = false;
    }
    int groups = 0;
    for (const std::vector<Token>& item : items) {
        if (item.size() > 1) {
            const int g = groups++;
            for (const Token& t : item) {
                SearchTerm st;
                st.kind = SearchTerm::Kind::Any;
                st.text = t.text;
                st.group = g;
                r.terms.push_back(st);
                if (g == 0) o.search.push_back(t.text);
            }
            if (g == 1) r.error = "Only one group with | is used.";
            continue;
        }
        const Token& t = item[0];
        SearchTerm st;
        st.text = t.text;
        if (t.negated) {
            st.kind = SearchTerm::Kind::Not;
            o.exclude.push_back(t.text);
        } else if (!t.quoted && looks_like_field(t.text)) {
            FieldCond fc;
            std::string err;
            if (parse_field_cond(t.text, fc, err)) {
                st.kind = SearchTerm::Kind::Field;
                o.where.push_back(fc);
            } else {
                o.all_of.push_back(t.text);
            }
        } else {
            o.all_of.push_back(t.text);
        }
        r.terms.push_back(st);
    }
    return r;
}

std::string term_label(const SearchTerm& t) {
    const bool quote = t.kind != SearchTerm::Kind::Field && t.text.find_first_of(" \t|") != std::string::npos;
    std::string s = quote ? "\"" + t.text + "\"" : t.text;
    if (t.kind == SearchTerm::Kind::Not) s = "-" + s;
    return s;
}

std::string join_search(const std::vector<SearchTerm>& terms) {
    std::string s;
    int last_group = -1;
    for (const SearchTerm& t : terms) {
        if (!s.empty()) s += t.kind == SearchTerm::Kind::Any && t.group == last_group ? " | " : " ";
        std::string label = term_label(t);
        // a single word that would read as a field or exclusion: quoted
        if (t.kind == SearchTerm::Kind::All && (looks_like_field(t.text) || (!t.text.empty() && t.text[0] == '-'))) {
            label = "\"" + t.text + "\"";
        }
        s += label;
        last_group = t.kind == SearchTerm::Kind::Any ? t.group : -1;
    }
    return s;
}

} // namespace fastlog::inspect
