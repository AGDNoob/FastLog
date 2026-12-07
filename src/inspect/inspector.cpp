#include "inspector.hpp"

#include <algorithm>
#include <cstring>

namespace fastlog::inspect {

namespace {

// Longest part of a single line that is inspected; the rest of a longer
// line is counted but not searched.
constexpr size_t kMaxLineBytes = 1 << 20;
// Distinct error/warning groups tracked per chunk; beyond that, new kinds of
// lines are still counted by level but not grouped.
constexpr size_t kMaxGroupsPerChunk = 20000;
// Characters of a line that go into its group pattern.
constexpr size_t kGroupTextBytes = 240;

constexpr uint32_t error_keyword_mask() {
    uint32_t m = 0;
    for (int i = 0; i < kKeywordCount; ++i) {
        if (kKeywords[i].kind == KeywordKind::Error) m |= 1u << i;
    }
    return m;
}
constexpr uint32_t kErrorKeywords = error_keyword_mask();

inline bool is_word_byte(unsigned char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
}

inline bool is_whole_word(const char* p, size_t len, size_t pos, size_t wlen) noexcept {
    const bool left = pos == 0 || !is_word_byte(static_cast<unsigned char>(p[pos - 1]));
    const bool right = pos + wlen >= len || !is_word_byte(static_cast<unsigned char>(p[pos + wlen]));
    return left && right;
}

// Is the level word at p[pos, pos + wlen) the line's level field, rather
// than a word in the message? (It is already known to be a whole word.)
bool is_level_token(const char* p, size_t len, size_t pos, size_t wlen) noexcept {
    bool upper = true;
    for (size_t i = 0; i < wlen; ++i) {
        if (p[pos + i] >= 'a' && p[pos + i] <= 'z') { upper = false; break; }
    }
    if (upper) return true; // ERROR, WARN, INFO
    if (pos == 0) return true; // "error: ...", "Info  ..."
    const char l = p[pos - 1];
    if (std::strchr("[<(\"'=|", l)) return true; // [error] <warn> level=info "level":"debug"
    const size_t after = pos + wlen;
    if (after >= len) return false;
    const char r = p[after];
    if (std::strchr("]>)\"'|:", r)) return true; // " error: ..."
    if (r == '\t') return true;
    if (r == ' ' && after + 1 < len && (p[after + 1] == ' ' || p[after + 1] == '\t')) return true; // column layout
    return false;
}

// "no error", "0 errors", "without error": not a problem.
bool is_negated(const char* p, size_t pos) noexcept {
    static const char* const kNeg[] = {"no ", "0 ", "zero ", "without ", "non-"};
    for (const char* n : kNeg) {
        const size_t k = std::strlen(n);
        if (pos < k) continue;
        bool eq = true;
        for (size_t i = 0; i < k; ++i) {
            if (ascii_upper(static_cast<unsigned char>(p[pos - k + i])) != ascii_upper(static_cast<unsigned char>(n[i]))) {
                eq = false;
                break;
            }
        }
        if (eq && (pos == k || !is_word_byte(static_cast<unsigned char>(p[pos - k - 1])))) return true;
    }
    return false;
}

uint64_t fnv1a(const std::string& s) noexcept {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

inline void put_utf8(std::string& s, uint32_t cp) {
    if (cp < 0x80) {
        s += static_cast<char>(cp);
    } else if (cp < 0x800) {
        s += static_cast<char>(0xC0 | (cp >> 6));
        s += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        s += static_cast<char>(0xE0 | (cp >> 12));
        s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        s += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        s += static_cast<char>(0xF0 | (cp >> 18));
        s += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        s += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

} // anonymous namespace

// ===========================================================================
// Query
// ===========================================================================

Query::Query(Options o) : opt_(std::move(o)) {
    auto tag = [](Kind k, size_t i) { return (static_cast<uint32_t>(k) << 24) | static_cast<uint32_t>(i); };
    auto case_sensitive = [&](const std::string& s) {
        switch (opt_.case_mode) {
            case CaseMode::Sensitive: return true;
            case CaseMode::Insensitive: return false;
            case CaseMode::Smart: break;
        }
        for (char c : s) {
            if (c >= 'A' && c <= 'Z') return true;
        }
        return false;
    };

    std::vector<Literal> lits;
    for (size_t i = 0; i < std::size(kLevelWords); ++i) lits.push_back({kLevelWords[i].word, false, tag(kLevelWord, i)});
    for (size_t i = 0; i < std::size(kKeywords); ++i) lits.push_back({kKeywords[i].text, false, tag(kKeyword, i)});
    // Empty texts would match everywhere; they're dropped.
    opt_.search.erase(std::remove(opt_.search.begin(), opt_.search.end(), std::string()), opt_.search.end());
    opt_.exclude.erase(std::remove(opt_.exclude.begin(), opt_.exclude.end(), std::string()), opt_.exclude.end());
    for (size_t i = 0; i < opt_.search.size(); ++i) {
        lits.push_back({opt_.search[i], case_sensitive(opt_.search[i]), tag(kSearch, i)});
    }
    for (size_t i = 0; i < opt_.exclude.size(); ++i) {
        lits.push_back({opt_.exclude[i], case_sensitive(opt_.exclude[i]), tag(kExclude, i)});
    }
    matcher_.build(std::move(lits));
    selects_ = !opt_.search.empty() || opt_.min_level != Level::None || opt_.all_lines;
}

// ===========================================================================
// ChunkInspector
// ===========================================================================

ChunkInspector::ChunkInspector(const Query& q, uint64_t file_size) : q_(q), file_size_(file_size) {
    r_.enabled = true;
}

void ChunkInspector::feed(const char* p, size_t n, uint64_t file_off) {
    if (n == 0) return;
    size_t start = 0;
    if (carry_active_) {
        const void* nl = std::memchr(p, '\n', n);
        const size_t k = nl ? static_cast<size_t>(static_cast<const char*>(nl) - p) : n;
        if (carry_.size() < kMaxLineBytes) carry_.append(p, std::min(k, kMaxLineBytes - carry_.size()));
        carry_len_ += k;
        if (!nl) return;
        // The line is complete.
        uint64_t full = carry_len_;
        const bool cr = k > 0 ? p[k - 1] == '\r' : (!carry_.empty() && carry_.back() == '\r');
        if (cr) {
            --full;
            if (carry_.size() == full + 1) carry_.pop_back();
        }
        carry_active_ = false;
        standalone_line(carry_.data(), std::min<size_t>(carry_.size(), full), carry_off_, full);
        start = k + 1;
        if (start >= n) return;
    }
    // Complete lines end at the last '\n' of the block; the rest is carried.
    size_t last = n;
    while (last > start && p[last - 1] != '\n') --last;
    if (last > start) process_region(p + start, last - start, file_off + start);
    if (last < n) {
        carry_active_ = true;
        carry_off_ = file_off + last;
        carry_len_ = n - last;
        carry_.assign(p + last, std::min(n - last, kMaxLineBytes));
    }
}

void ChunkInspector::finish() {
    if (carry_active_) {
        carry_active_ = false;
        uint64_t full = carry_len_;
        if (!carry_.empty() && carry_.size() == full && carry_.back() == '\r') {
            carry_.pop_back();
            --full;
        }
        standalone_line(carry_.data(), std::min<size_t>(carry_.size(), full), carry_off_, full);
    }
    if (utf16_line_open_) {
        utf16_line_open_ = false;
        if (pending_high_) put_utf8(carry_, 0xFFFD);
        pending_high_ = 0;
        if (!carry_.empty() && carry_.back() == '\r') carry_.pop_back();
        standalone_line(carry_.data(), carry_.size(), carry_off_, carry_.size());
    }
}

void ChunkInspector::feed_utf16(const unsigned char* p, size_t n, bool big_endian, uint64_t file_off) {
    for (size_t i = 0; i + 1 < n; i += 2) {
        const uint32_t u = big_endian ? (uint32_t(p[i]) << 8 | p[i + 1]) : (uint32_t(p[i + 1]) << 8 | p[i]);
        if (!utf16_line_open_) {
            utf16_line_open_ = true;
            carry_.clear();
            carry_off_ = file_off + i;
        }
        if (u == '\n') {
            if (pending_high_) { put_utf8(carry_, 0xFFFD); pending_high_ = 0; }
            if (!carry_.empty() && carry_.back() == '\r') carry_.pop_back();
            utf16_line_open_ = false;
            standalone_line(carry_.data(), carry_.size(), carry_off_, carry_.size());
            continue;
        }
        if (carry_.size() >= kMaxLineBytes) continue;
        if (u >= 0xD800 && u < 0xDC00) {
            if (pending_high_) put_utf8(carry_, 0xFFFD);
            pending_high_ = u;
            continue;
        }
        if (u >= 0xDC00 && u < 0xE000) {
            if (pending_high_) {
                put_utf8(carry_, 0x10000 + ((pending_high_ - 0xD800) << 10) + (u - 0xDC00));
                pending_high_ = 0;
            } else {
                put_utf8(carry_, 0xFFFD);
            }
            continue;
        }
        if (pending_high_) { put_utf8(carry_, 0xFFFD); pending_high_ = 0; }
        put_utf8(carry_, u);
    }
}

void ChunkInspector::standalone_line(const char* p, size_t len, uint64_t file_off, uint64_t full_len) {
    hits_.clear();
    q_.matcher().find(p, len, hits_);
    process_line(p, len, file_off, full_len, hits_.data(), hits_.size(), 0);
}

void ChunkInspector::process_region(const char* p, size_t n, uint64_t file_off) {
    hits_.clear();
    q_.matcher().find(p, n, hits_);
    const Hit* h = hits_.data();
    const Hit* const hend = h + hits_.size();
    size_t pos = 0;
    while (pos < n) {
        const char* nl = static_cast<const char*>(std::memchr(p + pos, '\n', n - pos));
        const size_t end = nl ? static_cast<size_t>(nl - p) : n;
        size_t len = end - pos;
        if (len && p[pos + len - 1] == '\r') --len;
        const Hit* h0 = h;
        while (h != hend && h->pos < end) ++h;
        process_line(p + pos, len, file_off + pos, len, h0, static_cast<size_t>(h - h0), static_cast<uint32_t>(pos));
        pos = end + 1;
    }
}

void ChunkInspector::process_line(const char* p, size_t len, uint64_t file_off, uint64_t full_len, const Hit* hits,
                                  size_t nhits, uint32_t hit_base) {
    r_.lines++;
    const Options& opt = q_.options();
    if (nhits == 0 && !opt.all_lines) {
        r_.level_lines[0]++;
        return; // the common case for most queries: nothing to look at
    }

    const auto& lits = q_.matcher().literals();
    Level level = Level::None;
    bool explicit_level = false;
    size_t level_pos = 0;
    uint32_t keywords = 0;
    bool search_hit = false, excluded = false;

    for (size_t i = 0; i < nhits; ++i) {
        const size_t rel = hits[i].pos - hit_base;
        const Literal& lit = lits[hits[i].literal];
        const size_t wlen = lit.text.size();
        if (rel + wlen > len) continue; // would run into the line break
        const uint32_t idx = Query::index_of(lit.tag);
        switch (Query::kind_of(lit.tag)) {
            case Query::kLevelWord:
                if (!explicit_level && rel < kLevelWindow && is_whole_word(p, len, rel, wlen) &&
                    is_level_token(p, len, rel, wlen)) {
                    level = kLevelWords[idx].level;
                    explicit_level = true;
                    level_pos = rel;
                }
                break;
            case Query::kKeyword: {
                const Keyword& k = kKeywords[idx];
                if (k.word_start && rel > 0 && is_word_byte(static_cast<unsigned char>(p[rel - 1]))) break;
                if (k.word_end && rel + wlen < len && is_word_byte(static_cast<unsigned char>(p[rel + wlen]))) break;
                if (idx == 0 && is_negated(p, rel)) break; // "error"
                keywords |= 1u << idx;
                break;
            }
            case Query::kSearch:
                if (!opt.whole_word || is_whole_word(p, len, rel, wlen)) search_hit = true;
                break;
            case Query::kExclude:
                if (!opt.whole_word || is_whole_word(p, len, rel, wlen)) excluded = true;
                break;
        }
    }

    if (!explicit_level && keywords) level = (keywords & kErrorKeywords) ? Level::Error : Level::Warning;
    r_.level_lines[static_cast<int>(level)]++;
    if (explicit_level) r_.lines_with_level_field++;
    for (uint32_t k = keywords; k; k &= k - 1) r_.keyword_lines[__builtin_ctz(k)]++;

    if (level >= Level::Warning) {
        const size_t b = file_size_ ? static_cast<size_t>(file_off * kHistogramBuckets / file_size_) : 0;
        auto& hist = level >= Level::Error ? r_.hist_errors : r_.hist_warnings;
        hist[std::min<size_t>(b, kHistogramBuckets - 1)]++;
        if (opt.groups) add_group(p, len, explicit_level ? level_pos : 0, level, file_off);
    }

    if (!q_.selects() || excluded) return;
    const bool selected = opt.all_lines || ((opt.search.empty() || search_hit) &&
                                            (opt.min_level == Level::None || level >= opt.min_level));
    if (!selected) return;
    r_.selected++;
    if (r_.matches.size() < opt.max_stored) {
        Match m;
        m.line = r_.lines;
        m.offset = file_off;
        m.length = static_cast<uint32_t>(std::min<uint64_t>(full_len, UINT32_MAX));
        m.level = level;
        m.flags = static_cast<uint8_t>((keywords ? kMatchHasKeyword : 0) | (search_hit ? kMatchHasSearchHit : 0));
        r_.matches.push_back(m);
    }
}

void ChunkInspector::add_group(const char* p, size_t len, size_t from, Level level, uint64_t file_off) {
    // Normalize: every word that contains a digit becomes '#', runs of
    // blanks become one space. Ids, times, sizes, addresses all collapse.
    std::string s;
    s.reserve(kGroupTextBytes);
    const size_t end = std::min(len, from + kGroupTextBytes);
    for (size_t i = from; i < end;) {
        const auto c = static_cast<unsigned char>(p[i]);
        if (is_word_byte(c)) {
            size_t j = i;
            bool digit = false;
            while (j < end && is_word_byte(static_cast<unsigned char>(p[j]))) {
                digit |= (p[j] >= '0' && p[j] <= '9');
                ++j;
            }
            if (digit) {
                // "blk_123" -> "blk_#", "0x7f3a" / "42" -> "#"; a minus sign
                // directly in front belongs to the number ("blk_-123").
                size_t d = i;
                while (d < j && !(p[d] >= '0' && p[d] <= '9')) ++d;
                if (d > i && p[d - 1] == '_') s.append(p + i, d - i);
                if (s.size() >= 1 && s.back() == '-' &&
                    (s.size() == 1 || s[s.size() - 2] == '_' || s[s.size() - 2] == ' ' ||
                     std::strchr("=:([{,", s[s.size() - 2]))) {
                    s.pop_back();
                }
                s += '#';
            } else {
                s.append(p + i, j - i);
            }
            i = j;
        } else if (c == ' ' || c == '\t') {
            if (!s.empty() && s.back() != ' ') s += ' ';
            ++i;
        } else {
            s += static_cast<char>(c);
            ++i;
        }
    }
    while (!s.empty() && s.back() == ' ') s.pop_back();

    const uint64_t h = fnv1a(s);
    auto it = group_index_.find(h);
    if (it != group_index_.end()) {
        Group& g = r_.groups[it->second];
        g.count++;
        if (level > g.level) g.level = level;
        r_.grouped_lines++;
        return;
    }
    if (r_.groups.size() >= kMaxGroupsPerChunk) return;
    group_index_.emplace(h, static_cast<uint32_t>(r_.groups.size()));
    Group g;
    g.pattern = std::move(s);
    g.count = 1;
    g.first_line = r_.lines;
    g.first_offset = file_off;
    g.level = level;
    r_.groups.push_back(std::move(g));
    r_.grouped_lines++;
}

Result ChunkInspector::merge(std::vector<Result>&& chunks, uint64_t max_stored, size_t keep_groups) {
    Result out;
    out.enabled = true;
    std::unordered_map<std::string, size_t> group_at;
    for (Result& c : chunks) {
        const uint64_t base = out.lines;
        out.lines += c.lines;
        for (int i = 0; i < kLevelCount; ++i) out.level_lines[i] += c.level_lines[i];
        out.lines_with_level_field += c.lines_with_level_field;
        for (int i = 0; i < kKeywordCount; ++i) out.keyword_lines[i] += c.keyword_lines[i];
        out.selected += c.selected;
        for (const Match& m : c.matches) {
            if (out.matches.size() >= max_stored) break;
            out.matches.push_back(m);
            out.matches.back().line += base;
        }
        out.grouped_lines += c.grouped_lines;
        for (Group& g : c.groups) {
            auto it = group_at.find(g.pattern);
            if (it != group_at.end()) {
                Group& o = out.groups[it->second];
                o.count += g.count;
                if (g.level > o.level) o.level = g.level;
                continue; // `o` came from an earlier chunk: its first occurrence stays
            }
            g.first_line += base;
            group_at.emplace(g.pattern, out.groups.size());
            out.groups.push_back(std::move(g));
        }
        for (int i = 0; i < kHistogramBuckets; ++i) {
            out.hist_errors[i] += c.hist_errors[i];
            out.hist_warnings[i] += c.hist_warnings[i];
        }
    }
    std::stable_sort(out.groups.begin(), out.groups.end(),
                     [](const Group& a, const Group& b) { return a.count > b.count; });
    if (out.groups.size() > keep_groups) out.groups.resize(keep_groups);
    return out;
}

} // namespace fastlog::inspect
