#include "inspector.hpp"
#include "textscan.hpp"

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
// Time buckets kept before they are made coarser (minute -> hour -> day).
constexpr size_t kMaxTimeBuckets = 100000;
// Criteria with more terms than this don't fit the per-line bit masks.
constexpr size_t kMaxTerms = 64;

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

inline bool starts_with(const char* p, size_t len, const char* s) noexcept {
    const size_t k = std::strlen(s);
    return len >= k && std::memcmp(p, s, k) == 0;
}

// "java.io.IOException: ...", "ValueError: ...", "Exception in thread ...":
// the last line(s) of a stack trace.
bool exception_like(const char* p, size_t len) noexcept {
    if (starts_with(p, len, "Exception in thread")) return true;
    size_t i = 0;
    while (i < len && (is_word_byte(static_cast<unsigned char>(p[i])) || p[i] == '.' || p[i] == '$')) ++i;
    if (i == 0 || (i < len && p[i] != ':')) return false;
    const std::string_view id(p, i);
    return id.find("Error") != std::string_view::npos || id.find("Exception") != std::string_view::npos ||
           id.find("Throwable") != std::string_view::npos;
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

// Level field and keywords of a line, from the hits of level words and
// keywords in it.
struct LineClass {
    Level level = Level::None;    // level field
    bool has_field = false;
    size_t level_pos = 0;
    uint32_t keywords = 0;

    Level keyword_level() const noexcept {
        return keywords ? ((keywords & kErrorKeywords) ? Level::Error : Level::Warning) : Level::None;
    }
};

void classify(const std::vector<Literal>& lits, const char* p, size_t len, const Hit* hits, size_t nhits,
              uint32_t hit_base, LineClass& c) {
    for (size_t i = 0; i < nhits; ++i) {
        const size_t rel = hits[i].pos - hit_base;
        const Literal& lit = lits[hits[i].literal];
        const size_t wlen = lit.text.size();
        if (rel + wlen > len) continue; // would run into the line break
        const uint32_t idx = Query::index_of(lit.tag);
        switch (Query::kind_of(lit.tag)) {
            case Query::kLevelWord:
                if (!c.has_field && rel < kLevelWindow && is_whole_word(p, len, rel, wlen) &&
                    is_level_token(p, len, rel, wlen)) {
                    c.level = kLevelWords[idx].level;
                    c.has_field = true;
                    c.level_pos = rel;
                }
                break;
            case Query::kKeyword: {
                const Keyword& k = kKeywords[idx];
                if (k.word_start && rel > 0 && is_word_byte(static_cast<unsigned char>(p[rel - 1]))) break;
                if (k.word_end && rel + wlen < len && is_word_byte(static_cast<unsigned char>(p[rel + wlen]))) break;
                if (idx == 0 && is_negated(p, rel)) break; // "error"
                c.keywords |= 1u << idx;
                break;
            }
            default: break;
        }
    }
}

bool smart_sensitive(const std::string& s, CaseMode mode, bool is_regex) {
    switch (mode) {
        case CaseMode::Sensitive: return true;
        case CaseMode::Insensitive: return false;
        case CaseMode::Smart: break;
    }
    for (size_t i = 0; i < s.size(); ++i) {
        if (is_regex && s[i] == '\\') { // \D \W \S \B \A \Z are not capitals
            ++i;
            continue;
        }
        if (s[i] >= 'A' && s[i] <= 'Z') return true;
    }
    return false;
}

void drop_empty(std::vector<std::string>& v) { v.erase(std::remove(v.begin(), v.end(), std::string()), v.end()); }

} // anonymous namespace

// ===========================================================================
// Query
// ===========================================================================

Query::Query(Options o) : opt_(std::move(o)) {
    if (opt_.default_year == 0) opt_.default_year = current_year();
    auto tag = [](Kind k, size_t i) { return (static_cast<uint32_t>(k) << 24) | static_cast<uint32_t>(i); };
    drop_empty(opt_.search);
    drop_empty(opt_.exclude);
    drop_empty(opt_.all_of);
    drop_empty(opt_.regex);
    if (opt_.all_of.size() > kMaxTerms) opt_.all_of.resize(kMaxTerms);
    if (opt_.where.size() > kMaxTerms) opt_.where.resize(kMaxTerms);
    if (opt_.regex.size() > kMaxTerms) opt_.regex.resize(kMaxTerms);

    for (const std::string& p : opt_.regex) {
        Regex re;
        std::string err;
        if (!re.compile(p, !smart_sensitive(p, opt_.case_mode, true), err) && error_.empty()) {
            error_ = "regex '" + p + "': " + err;
        }
        // A regex whose matches all start with a fixed text of 3+ bytes is
        // only tried where that text occurs (much less work per line).
        regex_prefix_.push_back(re.prefix().size() >= 3);
        regex_has_req_.push_back(regex_prefix_.back() || !re.required().empty());
        regexes_.push_back(std::move(re));
    }

    std::vector<Literal> stats, anchors, excludes;
    for (size_t i = 0; i < std::size(kLevelWords); ++i) stats.push_back({kLevelWords[i].word, false, tag(kLevelWord, i)});
    for (size_t i = 0; i < std::size(kKeywords); ++i) stats.push_back({kKeywords[i].text, false, tag(kKeyword, i)});
    for (size_t i = 0; i < opt_.search.size(); ++i) {
        anchors.push_back({opt_.search[i], smart_sensitive(opt_.search[i], opt_.case_mode, false), tag(kSearch, i)});
    }
    for (size_t i = 0; i < regexes_.size(); ++i) {
        if (regex_prefix_[i]) {
            anchors.push_back({regexes_[i].prefix(), regexes_[i].prefix_case_sensitive(), tag(kRegexReq, i)});
            continue;
        }
        for (const std::string& r : regexes_[i].required()) {
            anchors.push_back({r, regexes_[i].required_case_sensitive(), tag(kRegexReq, i)});
        }
    }
    for (size_t i = 0; i < opt_.all_of.size(); ++i) {
        anchors.push_back({opt_.all_of[i], smart_sensitive(opt_.all_of[i], opt_.case_mode, false), tag(kAllOf, i)});
    }
    for (size_t i = 0; i < opt_.where.size(); ++i) anchors.push_back({opt_.where[i].key, true, tag(kFieldKey, i)});
    for (size_t i = 0; i < opt_.exclude.size(); ++i) {
        excludes.push_back({opt_.exclude[i], smart_sensitive(opt_.exclude[i], opt_.case_mode, false), tag(kExclude, i)});
    }

    std::vector<Literal> dense = stats;
    dense.insert(dense.end(), anchors.begin(), anchors.end());
    dense.insert(dense.end(), excludes.begin(), excludes.end());
    matcher_.build(std::move(dense));
    std::vector<Literal> sparse = anchors;
    sparse.insert(sparse.end(), excludes.begin(), excludes.end());
    sparse_matcher_.build(std::move(sparse));
    level_matcher_.build(std::move(stats));

    text_criteria_ = !opt_.search.empty() || !opt_.regex.empty() || !opt_.all_of.empty() || !opt_.where.empty();
    const bool time_filter = opt_.since != kNoTime || opt_.until != kNoTime;
    selects_ = text_criteria_ || opt_.min_level != Level::None || opt_.all_lines || time_filter;
    needs_times_ = time_filter || opt_.match_times;

    // Can lines without an anchor literal be skipped unseen?
    bool anchored = true;
    if (!opt_.search.empty() || !opt_.regex.empty()) {
        for (bool has : regex_has_req_) anchored = anchored && has;
    } else if (opt_.all_of.empty() && opt_.where.empty()) {
        anchored = false;
    }
    sparse_ = !opt_.line_stats && text_criteria_ && anchored && opt_.min_level == Level::None && !opt_.all_lines &&
              !time_filter && !opt_.timeline && !opt_.groups;
}

// ===========================================================================
// Highlighter
// ===========================================================================

Highlighter::Highlighter(const Query& q) : q_(q) {
    for (size_t i = 0; i < q.regexes().size(); ++i) res_.push_back(std::make_unique<RegexSearcher>(q.regexes()[i]));
}

std::vector<std::pair<size_t, size_t>> Highlighter::spans(const char* p, size_t n) {
    std::vector<std::pair<size_t, size_t>> out;
    hits_.clear();
    q_.sparse_matcher().find(p, n, hits_);
    const auto& lits = q_.sparse_matcher().literals();
    const bool ww = q_.options().whole_word;
    for (const Hit& h : hits_) {
        const Literal& lit = lits[h.literal];
        const Query::Kind k = Query::kind_of(lit.tag);
        if (k != Query::kSearch && k != Query::kAllOf) continue;
        if (ww && !is_whole_word(p, n, h.pos, lit.text.size())) continue;
        out.push_back({h.pos, h.pos + lit.text.size()});
    }
    for (auto& re : res_) {
        size_t from = 0, b = 0, e = 0;
        while (from <= n && re->find(p, n, from, &b, &e)) {
            if (e > b) out.push_back({b, e});
            from = e > b ? e : b + 1;
        }
    }
    for (const FieldCond& c : q_.options().where) {
        std::string_view v;
        if (c.op != FieldCond::Op::Exists && find_field(p, n, c.key, v) && !v.empty()) {
            const size_t b = static_cast<size_t>(v.data() - p);
            out.push_back({b, b + v.size()});
        }
    }
    std::sort(out.begin(), out.end());
    std::vector<std::pair<size_t, size_t>> merged;
    for (const auto& s : out) {
        if (!merged.empty() && s.first <= merged.back().second) {
            merged.back().second = std::max(merged.back().second, s.second);
        } else {
            merged.push_back(s);
        }
    }
    return merged;
}

// ===========================================================================
// ChunkInspector
// ===========================================================================

ChunkInspector::ChunkInspector(const Query& q, uint64_t file_size)
    : q_(q), file_size_(file_size), year_(q.options().default_year) {
    r_.enabled = true;
}

ChunkInspector::~ChunkInspector() = default;

RegexSearcher& ChunkInspector::searcher(size_t i) {
    if (res_.size() <= i) res_.resize(q_.regexes().size());
    if (!res_[i]) res_[i] = std::make_unique<RegexSearcher>(q_.regexes()[i]);
    return *res_[i];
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

void ChunkInspector::seed(const char* p, size_t n, bool starts_at_line) {
    size_t s = 0;
    if (!starts_at_line) {
        const void* nl = std::memchr(p, '\n', n);
        if (!nl) return;
        s = static_cast<size_t>(static_cast<const char*>(nl) - p) + 1;
    }
    if (s >= n) return;
    Options o = q_.options();
    o.search.clear();
    o.regex.clear();
    o.all_of.clear();
    o.where.clear();
    o.exclude.clear();
    o.min_level = Level::None;
    o.since = o.until = kNoTime;
    o.all_lines = false;
    o.groups = false;
    o.timeline = false;
    o.match_times = false;
    o.line_stats = true;
    const Query plain(o);
    ChunkInspector tmp(plain, file_size_);
    tmp.feed(p + s, n - s, 0);
    entry_ = tmp.entry_;
    // the time of the open entry is needed if this query looks at times
    if (q_.needs_times() && entry_.open && entry_.time == kNoTime) entry_.time = entry_.last_time;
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
    if (q_.sparse()) {
        q_.sparse_matcher().find(p, len, hits_);
        ++r_.lines;
        if (!hits_.empty()) sparse_line(p, len, file_off, full_len, r_.lines, hits_.data(), hits_.size(), 0);
        return;
    }
    q_.matcher().find(p, len, hits_);
    process_line(p, len, file_off, full_len, hits_.data(), hits_.size(), 0);
}

void ChunkInspector::note_time(int64_t t) noexcept {
    if (t == kNoTime) return;
    if (r_.time_first == kNoTime || t < r_.time_first) r_.time_first = t;
    if (r_.time_last == kNoTime || t > r_.time_last) r_.time_last = t;
}

void ChunkInspector::process_region(const char* p, size_t n, uint64_t file_off) {
    if (q_.sparse()) {
        process_sparse(p, n, file_off);
        return;
    }
    hits_.clear();
    q_.matcher().find(p, n, hits_);
    const Hit* h = hits_.data();
    const Hit* const hend = h + hits_.size();
    size_t pos = 0;
    size_t last_start = 0;
    while (pos < n) {
        const char* nl = static_cast<const char*>(std::memchr(p + pos, '\n', n - pos));
        const size_t end = nl ? static_cast<size_t>(nl - p) : n;
        size_t len = end - pos;
        if (len && p[pos + len - 1] == '\r') --len;
        const Hit* h0 = h;
        while (h != hend && h->pos < end) ++h;
        last_start = pos;
        process_line(p + pos, len, file_off + pos, len, h0, static_cast<size_t>(h - h0), static_cast<uint32_t>(pos));
        pos = end + 1;
    }
    if (q_.options().timeline) {
        // Range of times: the first and last line of every block is enough
        // (logs are written in order); problem lines add theirs anyway.
        const char* e = static_cast<const char*>(std::memchr(p, '\n', n));
        note_time(parse_line_time(p, e ? static_cast<size_t>(e - p) : n, year_));
        note_time(parse_line_time(p + last_start, n - last_start, year_));
    }
}

void ChunkInspector::process_sparse(const char* p, size_t n, uint64_t file_off) {
    hits_.clear();
    q_.sparse_matcher().find(p, n, hits_);
    const Hit* h = hits_.data();
    const Hit* const hend = h + hits_.size();
    size_t counted = 0;          // newlines before this offset are counted
    uint64_t line_no = r_.lines; // lines before `counted`
    while (h != hend) {
        const size_t pos = h->pos;
        size_t ls = pos;
        while (ls > counted && p[ls - 1] != '\n') --ls;
        line_no += count_newlines(p + counted, ls - counted);
        const char* nl = static_cast<const char*>(std::memchr(p + pos, '\n', n - pos));
        const size_t end = nl ? static_cast<size_t>(nl - p) : n;
        size_t len = end - ls;
        if (len && p[ls + len - 1] == '\r') --len;
        const Hit* h0 = h;
        while (h != hend && h->pos < end) ++h;
        ++line_no;
        sparse_line(p + ls, len, file_off + ls, len, line_no, h0, static_cast<size_t>(h - h0), static_cast<uint32_t>(ls));
        counted = end + 1 < n ? end + 1 : n;
    }
    line_no += count_newlines(p + counted, n - counted);
    r_.lines = line_no;
}

void ChunkInspector::sparse_line(const char* p, size_t len, uint64_t file_off, uint64_t full_len, uint64_t line_no,
                                 const Hit* hits, size_t nhits, uint32_t hit_base) {
    bool excluded = false;
    if (!text_selected(p, len, hits, nhits, hit_base, &excluded) || excluded) return;
    r_.selected++;
    // Level and time are only needed for lines that are kept (-c: none).
    if (r_.matches.size() >= q_.options().max_stored) return;
    line_hits_.clear();
    q_.level_matcher().find(p, len, line_hits_);
    LineClass c;
    classify(q_.level_matcher().literals(), p, len, line_hits_.data(), line_hits_.size(), 0, c);
    const Level level = c.has_field ? c.level : c.keyword_level();
    const int64_t t = q_.options().match_times ? parse_line_time(p, len, year_) : kNoTime;
    store(line_no, file_off, full_len, level, static_cast<uint8_t>(kMatchHasSearchHit | (c.keywords ? kMatchHasKeyword : 0)), t);
}

bool ChunkInspector::text_selected(const char* p, size_t len, const Hit* hits, size_t nhits, uint32_t hit_base,
                                   bool* excluded) {
    const Options& opt = q_.options();
    const auto& lits = (q_.sparse() ? q_.sparse_matcher() : q_.matcher()).literals();
    bool any = false;
    uint64_t regex_seen = 0, all_seen = 0, field_seen = 0;
    for (size_t i = 0; i < nhits; ++i) {
        const size_t rel = hits[i].pos - hit_base;
        const Literal& lit = lits[hits[i].literal];
        const size_t wlen = lit.text.size();
        if (rel + wlen > len) continue;
        const uint32_t idx = Query::index_of(lit.tag);
        switch (Query::kind_of(lit.tag)) {
            case Query::kSearch:
                if (!opt.whole_word || is_whole_word(p, len, rel, wlen)) any = true;
                break;
            case Query::kExclude:
                if (!opt.whole_word || is_whole_word(p, len, rel, wlen)) *excluded = true;
                break;
            case Query::kRegexReq:
                // Prefix literal: the match can only start right here.
                if (!q_.regex_prefix_[idx]) regex_seen |= 1ull << idx;
                else if (!any && searcher(idx).matches_at(p, len, rel)) any = true;
                break;
            case Query::kAllOf:
                if (!opt.whole_word || is_whole_word(p, len, rel, wlen)) all_seen |= 1ull << idx;
                break;
            case Query::kFieldKey: field_seen |= 1ull << idx; break;
            default: break;
        }
    }
    if (*excluded) return false;
    if (!opt.search.empty() || !opt.regex.empty()) {
        for (size_t i = 0; !any && i < q_.regexes_.size(); ++i) {
            if (q_.regex_prefix_[i] || (q_.regex_has_req_[i] && !(regex_seen >> i & 1))) continue;
            if (searcher(i).matches(p, len)) any = true;
        }
        if (!any) return false;
    }
    const size_t na = opt.all_of.size();
    if (na && all_seen != (na == 64 ? ~0ull : (1ull << na) - 1)) return false;
    for (size_t i = 0; i < opt.where.size(); ++i) {
        if (!(field_seen >> i & 1) || !eval_field(opt.where[i], p, len)) return false;
    }
    return true;
}

void ChunkInspector::store(uint64_t line, uint64_t file_off, uint64_t full_len, Level level, uint8_t flags,
                           int64_t time) {
    if (r_.matches.size() >= q_.options().max_stored) return;
    Match m;
    m.line = line;
    m.offset = file_off;
    m.time = time;
    m.length = static_cast<uint32_t>(std::min<uint64_t>(full_len, UINT32_MAX));
    m.level = level;
    m.flags = flags;
    r_.matches.push_back(m);
}

void ChunkInspector::process_line(const char* p, size_t len, uint64_t file_off, uint64_t full_len, const Hit* hits,
                                  size_t nhits, uint32_t hit_base) {
    r_.lines++;
    const Options& opt = q_.options();
    LineClass c;
    if (nhits) classify(q_.matcher().literals(), p, len, hits, nhits, hit_base, c);
    const Level kw_level = c.keyword_level();

    // Does the line continue the entry above (stack trace, wrapped message)?
    bool cont = false;
    if (opt.multiline && entry_.open && !c.has_field && len > 0) {
        const char c0 = p[0];
        if (c0 == ' ' || c0 == '\t') {
            cont = true;
        } else if (starts_with(p, len, "Caused by") || starts_with(p, len, "Suppressed:") || starts_with(p, len, "...")) {
            cont = true;
        } else if (entry_.level >= Level::Warning && exception_like(p, len)) {
            cont = true;
        } else if (entry_.has_time && kw_level <= entry_.level && !starts_like_time(p, len)) {
            cont = true;
        }
    }

    Level level;
    int64_t t = kNoTime;
    if (cont) {
        level = entry_.level;
        r_.continuation_lines++;
        if (q_.needs_times()) t = entry_.time != kNoTime ? entry_.time : entry_.last_time;
    } else {
        level = c.has_field ? c.level : kw_level;
        r_.level_lines[static_cast<int>(level)]++;
        if (c.has_field) r_.lines_with_level_field++;
        const bool ts_like = len && starts_like_time(p, len);
        if (q_.needs_times() || (opt.timeline && level >= Level::Warning)) {
            t = parse_line_time(p, len, year_);
            if (t != kNoTime) {
                entry_.last_time = t;
                if (opt.timeline) note_time(t);
            }
        }
        entry_.open = opt.multiline && (c.has_field || ts_like || level >= Level::Warning);
        entry_.has_time = ts_like;
        entry_.level = level;
        entry_.time = t;
        if (t == kNoTime && q_.needs_times()) t = entry_.last_time; // unstructured line: time of the line above
        if (level >= Level::Warning) {
            const size_t b = file_size_ ? static_cast<size_t>(file_off * kHistogramBuckets / file_size_) : 0;
            auto& hist = level >= Level::Error ? r_.hist_errors : r_.hist_warnings;
            hist[std::min<size_t>(b, kHistogramBuckets - 1)]++;
            if (opt.timeline) count_time(t, level);
            if (opt.groups) add_group(p, len, c.has_field ? c.level_pos : 0, level, file_off);
        }
    }
    for (uint32_t k = c.keywords; k; k &= k - 1) r_.keyword_lines[__builtin_ctz(k)]++;

    if (!q_.selects()) return;
    bool excluded = false;
    if ((q_.has_text_criteria() || !opt.exclude.empty()) && (nhits || q_.has_text_criteria())) {
        if (!text_selected(p, len, hits, nhits, hit_base, &excluded)) return;
    }
    if (opt.min_level != Level::None && level < opt.min_level) return;
    if (opt.since != kNoTime || opt.until != kNoTime) {
        if (t == kNoTime) return;
        if (opt.since != kNoTime && t < opt.since) return;
        if (opt.until != kNoTime && t > opt.until) return;
    }
    r_.selected++;
    const uint8_t flags = static_cast<uint8_t>((c.keywords ? kMatchHasKeyword : 0) |
                                               (q_.has_text_criteria() ? kMatchHasSearchHit : 0) |
                                               (cont ? kMatchContinuation : 0));
    store(r_.lines, file_off, full_len, level, flags, opt.match_times ? t : kNoTime);
}

void ChunkInspector::count_time(int64_t t, Level level) {
    if (t == kNoTime) return;
    const int64_t unit = r_.time_unit;
    const int64_t b = (t >= 0 ? t / unit : (t - unit + 1) / unit) * unit;
    auto it = time_index_.find(b);
    TimeCount* tc;
    if (it == time_index_.end()) {
        time_index_.emplace(b, static_cast<uint32_t>(r_.time_counts.size()));
        r_.time_counts.push_back({b, 0, 0});
        tc = &r_.time_counts.back();
    } else {
        tc = &r_.time_counts[it->second];
    }
    if (level >= Level::Error) tc->errors++;
    else tc->warnings++;
    if (r_.time_counts.size() > kMaxTimeBuckets) {
        // Coarser buckets: minute -> hour -> day -> 30 days.
        r_.time_unit = unit == 60000 ? 3600000 : unit == 3600000 ? 86400000 : unit * 30;
        std::vector<TimeCount> old;
        old.swap(r_.time_counts);
        time_index_.clear();
        for (const TimeCount& x : old) {
            const int64_t u = r_.time_unit;
            const int64_t nb = (x.t >= 0 ? x.t / u : (x.t - u + 1) / u) * u;
            auto j = time_index_.find(nb);
            if (j == time_index_.end()) {
                time_index_.emplace(nb, static_cast<uint32_t>(r_.time_counts.size()));
                r_.time_counts.push_back({nb, x.errors, x.warnings});
            } else {
                r_.time_counts[j->second].errors += x.errors;
                r_.time_counts[j->second].warnings += x.warnings;
            }
        }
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
    for (const Result& c : chunks) out.time_unit = std::max(out.time_unit, c.time_unit);
    std::unordered_map<int64_t, size_t> time_at;
    for (Result& c : chunks) {
        const uint64_t base = out.lines;
        out.lines += c.lines;
        for (int i = 0; i < kLevelCount; ++i) out.level_lines[i] += c.level_lines[i];
        out.continuation_lines += c.continuation_lines;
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
        if (c.time_first != kNoTime && (out.time_first == kNoTime || c.time_first < out.time_first)) out.time_first = c.time_first;
        if (c.time_last != kNoTime && (out.time_last == kNoTime || c.time_last > out.time_last)) out.time_last = c.time_last;
        const int64_t u = out.time_unit;
        for (const TimeCount& x : c.time_counts) {
            const int64_t b = (x.t >= 0 ? x.t / u : (x.t - u + 1) / u) * u;
            auto it = time_at.find(b);
            if (it == time_at.end()) {
                time_at.emplace(b, out.time_counts.size());
                out.time_counts.push_back({b, x.errors, x.warnings});
            } else {
                out.time_counts[it->second].errors += x.errors;
                out.time_counts[it->second].warnings += x.warnings;
            }
        }
    }
    std::sort(out.time_counts.begin(), out.time_counts.end(), [](const TimeCount& a, const TimeCount& b) { return a.t < b.t; });
    std::stable_sort(out.groups.begin(), out.groups.end(),
                     [](const Group& a, const Group& b) { return a.count > b.count; });
    if (out.groups.size() > keep_groups) out.groups.resize(keep_groups);
    return out;
}

} // namespace fastlog::inspect
