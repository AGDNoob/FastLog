#include "wire.hpp"

#include <cstring>

namespace fastlog::io::wire {

// writer

void Writer::var(uint64_t v) {
    while (v >= 0x80) {
        u8(static_cast<uint8_t>(v | 0x80));
        v >>= 7;
    }
    u8(static_cast<uint8_t>(v));
}

void Writer::svar(int64_t v) {
    var((static_cast<uint64_t>(v) << 1) ^ (v < 0 ? ~uint64_t{0} : uint64_t{0}));
}

void Writer::f64(double v) {
    uint64_t bits;
    std::memcpy(&bits, &v, 8);
    for (int i = 0; i < 8; ++i) u8(static_cast<uint8_t>(bits >> (8 * i)));
}

void Writer::str(const std::string& s) {
    var(s.size());
    b_.append(s);
}

void Writer::strs(const std::vector<std::string>& v) {
    var(v.size());
    for (const auto& s : v) str(s);
}

// reader

uint8_t Reader::u8() {
    if (!ok_ || pos_ >= n_) {
        ok_ = false;
        return 0;
    }
    return static_cast<uint8_t>(p_[pos_++]);
}

uint64_t Reader::var() {
    uint64_t v = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        const uint8_t b = u8();
        if (!ok_) return 0;
        v |= static_cast<uint64_t>(b & 0x7F) << shift;
        if (!(b & 0x80)) return v;
    }
    ok_ = false; // > 10 bytes
    return 0;
}

// wrap-around on purpose, a damaged frame can hold anything (ubsan found this one)
static int64_t wrap_sub(int64_t a, int64_t b) { return static_cast<int64_t>(static_cast<uint64_t>(a) - static_cast<uint64_t>(b)); }
static int64_t wrap_add(int64_t a, int64_t b) { return static_cast<int64_t>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b)); }

int64_t Reader::svar() {
    const uint64_t u = var();
    return static_cast<int64_t>((u >> 1) ^ (~(u & 1) + 1));
}

double Reader::f64() {
    uint64_t bits = 0;
    for (int i = 0; i < 8; ++i) bits |= static_cast<uint64_t>(u8()) << (8 * i);
    double v;
    std::memcpy(&v, &bits, 8);
    return v;
}

size_t Reader::count(size_t min_bytes) {
    const uint64_t c = var();
    if (!ok_ || min_bytes == 0 || c > (n_ - pos_) / min_bytes) {
        ok_ = false;
        return 0;
    }
    return static_cast<size_t>(c);
}

std::string Reader::str() {
    const size_t len = count(1);
    if (!ok_) return {};
    std::string s(p_ + pos_, len);
    pos_ += len;
    return s;
}

std::vector<std::string> Reader::strs() {
    const size_t c = count(1);
    std::vector<std::string> v;
    v.reserve(c);
    for (size_t i = 0; i < c && ok_; ++i) v.push_back(str());
    return v;
}

namespace {

template <typename E>
E enum_of(Reader& r, int count) {
    const uint8_t v = r.u8();
    if (v >= count) r.fail();
    return static_cast<E>(v < count ? v : 0);
}

} // namespace

void put(Writer& w, const inspect::Options& o) {
    w.strs(o.search);
    w.strs(o.regex);
    w.strs(o.all_of);
    w.var(o.where.size());
    for (const auto& c : o.where) {
        w.str(c.key);
        w.u8(static_cast<uint8_t>(c.op));
        w.str(c.value);
        w.f64(c.number);
        w.boolean(c.numeric);
    }
    w.strs(o.exclude);
    w.u8(static_cast<uint8_t>(o.case_mode));
    w.boolean(o.whole_word);
    w.u8(static_cast<uint8_t>(o.min_level));
    w.svar(o.since);
    w.svar(o.until);
    w.boolean(o.all_lines);
    w.var(o.max_stored);
    w.boolean(o.groups);
    w.boolean(o.line_stats);
    w.boolean(o.multiline);
    w.boolean(o.timeline);
    w.boolean(o.match_times);
    w.svar(o.default_year);
}

bool get(Reader& r, inspect::Options& o) {
    o = inspect::Options();
    o.search = r.strs();
    o.regex = r.strs();
    o.all_of = r.strs();
    const size_t nw = r.count(12);
    for (size_t i = 0; i < nw && r.ok(); ++i) {
        inspect::FieldCond c;
        c.key = r.str();
        c.op = enum_of<inspect::FieldCond::Op>(r, 9);
        c.value = r.str();
        c.number = r.f64();
        c.numeric = r.boolean();
        o.where.push_back(std::move(c));
    }
    o.exclude = r.strs();
    o.case_mode = enum_of<inspect::CaseMode>(r, 3);
    o.whole_word = r.boolean();
    o.min_level = enum_of<inspect::Level>(r, inspect::kLevelCount);
    o.since = r.svar();
    o.until = r.svar();
    o.all_lines = r.boolean();
    o.max_stored = r.var();
    o.groups = r.boolean();
    o.line_stats = r.boolean();
    o.multiline = r.boolean();
    o.timeline = r.boolean();
    o.match_times = r.boolean();
    o.default_year = static_cast<int>(r.svar());
    return r.ok();
}

void put(Writer& w, const inspect::EntryState& e) {
    w.boolean(e.open);
    w.boolean(e.has_time);
    w.u8(static_cast<uint8_t>(e.level));
    w.svar(e.time);
    w.svar(e.last_time);
    w.boolean(e.gap);
    w.boolean(e.go);
}

bool get(Reader& r, inspect::EntryState& e) {
    e.open = r.boolean();
    e.has_time = r.boolean();
    e.level = enum_of<inspect::Level>(r, inspect::kLevelCount);
    e.time = r.svar();
    e.last_time = r.svar();
    e.gap = r.boolean();
    e.go = r.boolean();
    return r.ok();
}

void put(Writer& w, const FileStats& f) {
    w.str(f.filename);
    w.var(f.total_bytes);
    const ChunkStats& s = f.stats;
    for (uint64_t v : {s.lines, s.empty_lines, s.line_length_sum, s.max_line_length, s.ascii_chars, s.non_ascii_chars,
                       s.invalid_sequences, s.crlf_count, s.lf_count}) {
        w.var(v);
    }
    for (uint64_t v : s.delimiters) w.var(v);
    w.boolean(f.has_bom);
    w.u8(static_cast<uint8_t>(f.encoding));
    w.u8(static_cast<uint8_t>(f.status));
    w.str(f.error_message);
    w.str(f.path_utf8);
    w.str(f.source_path_utf8);
    w.var(f.compressed_bytes);
    w.var(f.data_start);
    w.var(f.analyzed_end);
    w.var(f.head_hash);
    w.var(f.head_len);
    w.boolean(f.byte_stats);

    const inspect::Result& r = f.insights;
    w.boolean(r.enabled);
    w.var(r.lines);
    for (uint64_t v : r.level_lines) w.var(v);
    w.var(r.continuation_lines);
    w.var(r.lines_with_level_field);
    w.svar(r.time_first);
    w.svar(r.time_last);
    w.svar(r.time_unit);
    w.var(r.time_counts.size());
    int64_t prev_t = 0;
    for (const auto& tc : r.time_counts) {
        w.svar(wrap_sub(tc.t, prev_t));
        prev_t = tc.t;
        w.var(tc.errors);
        w.var(tc.warnings);
    }
    for (uint64_t v : r.keyword_lines) w.var(v);
    w.var(r.selected);
    // file order -> small deltas
    w.var(r.matches.size());
    uint64_t prev_line = 0, prev_off = 0;
    int64_t prev_time = 0;
    for (const auto& m : r.matches) {
        w.svar(static_cast<int64_t>(m.line - prev_line));
        w.svar(static_cast<int64_t>(m.offset - prev_off));
        const bool has_time = m.time != inspect::kNoTime;
        w.u8(static_cast<uint8_t>(static_cast<uint8_t>(m.level) | (m.flags << 3) | (has_time ? 0x80 : 0)));
        if (has_time) {
            w.svar(wrap_sub(m.time, prev_time));
            prev_time = m.time;
        }
        w.var(m.length);
        prev_line = m.line;
        prev_off = m.offset;
    }
    w.var(r.groups.size());
    for (const auto& g : r.groups) {
        w.str(g.pattern);
        w.var(g.count);
        w.var(g.first_line);
        w.var(g.first_offset);
        w.u8(static_cast<uint8_t>(g.level));
    }
    w.var(r.grouped_lines);
    w.var(r.pos_unit);
    for (uint32_t v : r.pos_errors) w.var(v);
    for (uint32_t v : r.pos_warnings) w.var(v);
    put(w, r.end_entry);
    w.boolean(r.open_last_line);
}

bool get(Reader& r, FileStats& f) {
    f = FileStats();
    f.filename = r.str();
    f.total_bytes = r.var();
    ChunkStats& s = f.stats;
    for (uint64_t* v : {&s.lines, &s.empty_lines, &s.line_length_sum, &s.max_line_length, &s.ascii_chars,
                        &s.non_ascii_chars, &s.invalid_sequences, &s.crlf_count, &s.lf_count}) {
        *v = r.var();
    }
    for (uint64_t& v : s.delimiters) v = r.var();
    f.has_bom = r.boolean();
    f.encoding = enum_of<FileStats::Encoding>(r, 5);
    f.status = enum_of<FileStats::Status>(r, 3);
    f.error_message = r.str();
    f.path_utf8 = r.str();
    f.source_path_utf8 = r.str();
    f.compressed_bytes = r.var();
    f.data_start = r.var();
    f.analyzed_end = r.var();
    f.head_hash = r.var();
    f.head_len = static_cast<uint32_t>(r.var());
    f.byte_stats = r.boolean();

    inspect::Result& res = f.insights;
    res.enabled = r.boolean();
    res.lines = r.var();
    for (uint64_t& v : res.level_lines) v = r.var();
    res.continuation_lines = r.var();
    res.lines_with_level_field = r.var();
    res.time_first = r.svar();
    res.time_last = r.svar();
    res.time_unit = r.svar();
    const size_t ntc = r.count(3);
    res.time_counts.reserve(ntc);
    int64_t prev_t = 0;
    for (size_t i = 0; i < ntc && r.ok(); ++i) {
        inspect::TimeCount tc;
        tc.t = wrap_add(prev_t, r.svar());
        prev_t = tc.t;
        tc.errors = static_cast<uint32_t>(r.var());
        tc.warnings = static_cast<uint32_t>(r.var());
        res.time_counts.push_back(tc);
    }
    for (uint64_t& v : res.keyword_lines) v = r.var();
    res.selected = r.var();
    const size_t nm = r.count(4);
    res.matches.reserve(nm);
    uint64_t prev_line = 0, prev_off = 0;
    int64_t prev_time = 0;
    for (size_t i = 0; i < nm && r.ok(); ++i) {
        inspect::Match m;
        m.line = prev_line + static_cast<uint64_t>(r.svar());
        m.offset = prev_off + static_cast<uint64_t>(r.svar());
        const uint8_t bits = r.u8();
        if ((bits & 7) >= inspect::kLevelCount) r.fail();
        m.level = static_cast<inspect::Level>((bits & 7) < inspect::kLevelCount ? bits & 7 : 0);
        m.flags = static_cast<uint8_t>((bits >> 3) & 0x0F);
        if (bits & 0x80) {
            m.time = wrap_add(prev_time, r.svar());
            prev_time = m.time;
        }
        m.length = static_cast<uint32_t>(r.var());
        prev_line = m.line;
        prev_off = m.offset;
        res.matches.push_back(m);
    }
    const size_t ng = r.count(5);
    res.groups.reserve(ng);
    for (size_t i = 0; i < ng && r.ok(); ++i) {
        inspect::Group g;
        g.pattern = r.str();
        g.count = r.var();
        g.first_line = r.var();
        g.first_offset = r.var();
        g.level = enum_of<inspect::Level>(r, inspect::kLevelCount);
        res.groups.push_back(std::move(g));
    }
    res.grouped_lines = r.var();
    res.pos_unit = r.var();
    if (res.pos_unit == 0) r.fail();
    for (uint32_t& v : res.pos_errors) v = static_cast<uint32_t>(r.var());
    for (uint32_t& v : res.pos_warnings) v = static_cast<uint32_t>(r.var());
    get(r, res.end_entry);
    res.open_last_line = r.boolean();
    return r.ok();
}

std::string frame(uint32_t id, uint8_t type, const std::string& payload) {
    const uint32_t len = static_cast<uint32_t>(payload.size() + 5);
    std::string out;
    out.reserve(payload.size() + 9);
    for (uint32_t v : {len, id}) {
        for (int i = 0; i < 4; ++i) out += static_cast<char>((v >> (8 * i)) & 0xFF);
    }
    out += static_cast<char>(type);
    out += payload;
    return out;
}

} // namespace fastlog::io::wire
