#include "canvas.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

namespace fastlog::gui {

namespace {

struct GlyphRec {
    uint16_t cp;
    int16_t x0, y0;
    uint8_t w, h, adv;
    uint32_t off;
};

struct AtlasRec {
    int role, scale, px, ascent, descent, line_height;
    unsigned count, data_size;
    const GlyphRec* glyphs;
    const unsigned char* data;
};

#include "font_data.inc"

inline uint32_t blend_px(uint32_t dst, Color c, uint32_t a) { // a: 0..255
    const uint32_t ia = 255 - a;
    const uint32_t r = (((c >> 16) & 0xFF) * a + ((dst >> 16) & 0xFF) * ia + 127) / 255;
    const uint32_t g = (((c >> 8) & 0xFF) * a + ((dst >> 8) & 0xFF) * ia + 127) / 255;
    const uint32_t b = ((c & 0xFF) * a + (dst & 0xFF) * ia + 127) / 255;
    return (r << 16) | (g << 8) | b;
}

inline float clamp01(float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }

float sd_round_rect(float px, float py, float cx, float cy, float hw, float hh, float r) {
    const float qx = std::fabs(px - cx) - (hw - r);
    const float qy = std::fabs(py - cy) - (hh - r);
    const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
}

} // anonymous namespace

Color mix(Color a, Color b, float t) {
    t = clamp01(t);
    auto ch = [&](int s) {
        const float x = static_cast<float>((a >> s) & 0xFF), y = static_cast<float>((b >> s) & 0xFF);
        return static_cast<uint32_t>(x + (y - x) * t + 0.5f) << s;
    };
    return ch(24) | ch(16) | ch(8) | ch(0);
}

Rect Rect::intersect(const Rect& o) const {
    const int x0 = std::max(x, o.x), y0 = std::max(y, o.y);
    const int x1 = std::min(right(), o.right()), y1 = std::min(bottom(), o.bottom());
    return {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
}

// ===========================================================================
// Fonts
// ===========================================================================

uint32_t next_codepoint(std::string_view s, size_t& i) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
        ++i;
        return c;
    }
    int len = 0;
    uint32_t cp = 0;
    if (c >= 0xC2 && c <= 0xDF) { len = 2; cp = c & 0x1F; }
    else if (c >= 0xE0 && c <= 0xEF) { len = 3; cp = c & 0x0F; }
    else if (c >= 0xF0 && c <= 0xF4) { len = 4; cp = c & 0x07; }
    if (len == 0 || i + len > s.size()) {
        ++i;
        return 0xFFFD;
    }
    for (int k = 1; k < len; ++k) {
        const auto cc = static_cast<unsigned char>(s[i + k]);
        if ((cc & 0xC0) != 0x80) {
            ++i;
            return 0xFFFD;
        }
        cp = (cp << 6) | (cc & 0x3F);
    }
    if ((len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp < 0xE000))) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF))) {
        ++i;
        return 0xFFFD;
    }
    i += len;
    return cp;
}

const Font& Font::get(FontRole role, int scale_percent) {
    static std::mutex mu;
    static std::map<std::pair<int, int>, std::unique_ptr<Font>> cache;
    // nearest available scale
    const int scales[] = {100, 125, 150, 200};
    int best = 100;
    for (int s : scales) {
        if (std::abs(s - scale_percent) < std::abs(best - scale_percent)) best = s;
    }
    std::lock_guard<std::mutex> lock(mu);
    auto key = std::make_pair(static_cast<int>(role), best);
    auto it = cache.find(key);
    if (it != cache.end()) return *it->second;

    const AtlasRec* rec = nullptr;
    for (const AtlasRec& a : kAtlases) {
        if (a.role == static_cast<int>(role) && a.scale == best) rec = &a;
    }
    auto f = std::make_unique<Font>();
    f->px_ = rec->px;
    f->ascent_ = rec->ascent;
    f->descent_ = rec->descent;
    f->line_height_ = rec->line_height;

    // Run-length decode (0x00/0xFF followed by a repeat count), then
    // expand 4-bit alpha to 8 bits with a slight contrast curve (thin
    // light-on-dark text otherwise looks washed out).
    std::vector<uint8_t> nib;
    nib.reserve(rec->data_size);
    for (size_t i = 0; nib.size() < rec->data_size;) {
        const uint8_t b = rec->data[i++];
        nib.push_back(b);
        if (b == 0x00 || b == 0xFF) {
            const unsigned extra = rec->data[i++];
            nib.insert(nib.end(), extra, b);
        }
    }
    uint8_t curve[16];
    for (int v = 0; v < 16; ++v) curve[v] = static_cast<uint8_t>(std::lround(255.0 * std::pow(v / 15.0, 0.80)));

    size_t total = 0;
    for (unsigned g = 0; g < rec->count; ++g) total += size_t(rec->glyphs[g].w) * rec->glyphs[g].h;
    f->pixels_.resize(total + 1);
    std::vector<size_t> starts(rec->count);
    size_t at = 0;
    for (unsigned g = 0; g < rec->count; ++g) {
        const GlyphRec& gr = rec->glyphs[g];
        starts[g] = at;
        const size_t n = size_t(gr.w) * gr.h;
        for (size_t p = 0; p < n; ++p) {
            const uint8_t byte = nib[gr.off + p / 2];
            f->pixels_[at + p] = curve[(p & 1) ? (byte >> 4) : (byte & 15)];
        }
        at += n;
    }
    for (unsigned g = 0; g < rec->count; ++g) {
        const GlyphRec& gr = rec->glyphs[g];
        Glyph gl{gr.x0, gr.y0, gr.w, gr.h, gr.adv, f->pixels_.data() + starts[g]};
        if (gr.cp < 0x180) {
            f->direct_[gr.cp] = gl;
            f->has_direct_[gr.cp] = true;
        } else {
            f->cps_.push_back(gr.cp);
            f->glyphs_.push_back(gl);
        }
        if (gr.cp == 0xFFFD) f->missing_ = gl;
    }
    const Font& ref = *f;
    cache.emplace(key, std::move(f));
    return ref;
}

const Font::Glyph& Font::glyph(uint32_t cp) const {
    if (cp < 0x180) return has_direct_[cp] ? direct_[cp] : missing_;
    auto it = std::lower_bound(cps_.begin(), cps_.end(), cp);
    if (it != cps_.end() && *it == cp) return glyphs_[static_cast<size_t>(it - cps_.begin())];
    return missing_;
}

int Font::width(std::string_view s) const {
    int w = 0;
    for (size_t i = 0; i < s.size();) {
        const uint32_t cp = next_codepoint(s, i);
        if (cp == '\t') {
            const int tab = char_width() * 4;
            w = (w / tab + 1) * tab;
        } else {
            w += glyph(cp).adv;
        }
    }
    return w;
}

// ===========================================================================
// Canvas
// ===========================================================================

void Canvas::resize(int w, int h) {
    w_ = std::max(1, w);
    h_ = std::max(1, h);
    px_.assign(static_cast<size_t>(w_) * h_, 0);
    clip_ = {0, 0, w_, h_};
    clip_stack_.clear();
}

void Canvas::push_clip(const Rect& r) {
    clip_stack_.push_back(clip_);
    clip_ = clip_.intersect(r);
}

void Canvas::pop_clip() {
    if (clip_stack_.empty()) return;
    clip_ = clip_stack_.back();
    clip_stack_.pop_back();
}

void Canvas::clear(Color c) { std::fill(px_.begin(), px_.end(), c & 0xFFFFFF); }

void Canvas::blend(int x, int y, Color c, int coverage) {
    if (!clip_.contains(x, y) || coverage <= 0) return;
    const uint32_t a = (static_cast<uint32_t>(coverage) * (c >> 24) + 127) / 255;
    uint32_t& d = px_[static_cast<size_t>(y) * w_ + x];
    d = a >= 255 ? (c & 0xFFFFFF) : blend_px(d, c, a);
}

void Canvas::fill_rect(const Rect& r0, Color c) {
    const Rect r = r0.intersect(clip_);
    if (r.empty()) return;
    const uint32_t a = c >> 24;
    for (int y = r.y; y < r.bottom(); ++y) {
        uint32_t* row = px_.data() + static_cast<size_t>(y) * w_;
        if (a == 255) {
            std::fill(row + r.x, row + r.right(), c & 0xFFFFFF);
        } else {
            for (int x = r.x; x < r.right(); ++x) row[x] = blend_px(row[x], c, a);
        }
    }
}

template <class Coverage>
void Canvas::fill_shape(int x0, int y0, int x1, int y1, Color c, Coverage cov) {
    const Rect r = Rect{x0, y0, x1 - x0, y1 - y0}.intersect(clip_);
    for (int y = r.y; y < r.bottom(); ++y) {
        for (int x = r.x; x < r.right(); ++x) {
            const float v = cov(x + 0.5f, y + 0.5f);
            if (v > 0.002f) blend(x, y, c, static_cast<int>(v * 255.0f + 0.5f));
        }
    }
}

void Canvas::fill_round_rect(const Rect& r, float radius, Color c) {
    if (r.empty()) return;
    radius = std::min(radius, std::min(r.w, r.h) / 2.0f);
    const int ri = static_cast<int>(std::ceil(radius));
    if (ri <= 0) {
        fill_rect(r, c);
        return;
    }
    // Solid middle band, solid center of the corner rows, SDF only in corners.
    fill_rect({r.x, r.y + ri, r.w, r.h - 2 * ri}, c);
    fill_rect({r.x + ri, r.y, r.w - 2 * ri, ri}, c);
    fill_rect({r.x + ri, r.bottom() - ri, r.w - 2 * ri, ri}, c);
    const float cx = r.x + r.w / 2.0f, cy = r.y + r.h / 2.0f, hw = r.w / 2.0f, hh = r.h / 2.0f;
    auto cov = [&](float px, float py) { return clamp01(0.5f - sd_round_rect(px, py, cx, cy, hw, hh, radius)); };
    fill_shape(r.x, r.y, r.x + ri, r.y + ri, c, cov);
    fill_shape(r.right() - ri, r.y, r.right(), r.y + ri, c, cov);
    fill_shape(r.x, r.bottom() - ri, r.x + ri, r.bottom(), c, cov);
    fill_shape(r.right() - ri, r.bottom() - ri, r.right(), r.bottom(), c, cov);
}

void Canvas::fill_round_rect_gradient(const Rect& r, float radius, Color top, Color bottom) {
    if (r.empty()) return;
    radius = std::min(radius, std::min(r.w, r.h) / 2.0f);
    const float cx = r.x + r.w / 2.0f, cy = r.y + r.h / 2.0f, hw = r.w / 2.0f, hh = r.h / 2.0f;
    const Rect cr = r.intersect(clip_);
    for (int y = cr.y; y < cr.bottom(); ++y) {
        const Color c = mix(top, bottom, (y - r.y + 0.5f) / static_cast<float>(r.h));
        for (int x = cr.x; x < cr.right(); ++x) {
            const float v = clamp01(0.5f - sd_round_rect(x + 0.5f, y + 0.5f, cx, cy, hw, hh, radius));
            if (v > 0.002f) blend(x, y, c, static_cast<int>(v * 255.0f + 0.5f));
        }
    }
}

void Canvas::stroke_round_rect(const Rect& r, float radius, float width, Color c) {
    if (r.empty()) return;
    radius = std::min(radius, std::min(r.w, r.h) / 2.0f);
    const float cx = r.x + r.w / 2.0f, cy = r.y + r.h / 2.0f, hw = r.w / 2.0f, hh = r.h / 2.0f;
    const int band = static_cast<int>(std::ceil(std::max(radius, width))) + 1;
    auto cov = [&](float px, float py) {
        const float d = sd_round_rect(px, py, cx, cy, hw, hh, radius);
        return clamp01(0.5f - d) - clamp01(0.5f - (d + width));
    };
    // Only the border band needs evaluating.
    fill_shape(r.x, r.y, r.right(), r.y + band, c, cov);
    fill_shape(r.x, r.bottom() - band, r.right(), r.bottom(), c, cov);
    fill_shape(r.x, r.y + band, r.x + band, r.bottom() - band, c, cov);
    fill_shape(r.right() - band, r.y + band, r.right(), r.bottom() - band, c, cov);
}

void Canvas::fill_circle(float cx, float cy, float radius, Color c) {
    fill_shape(static_cast<int>(cx - radius - 1), static_cast<int>(cy - radius - 1), static_cast<int>(cx + radius + 2),
               static_cast<int>(cy + radius + 2), c, [&](float px, float py) {
                   return clamp01(radius + 0.5f - std::hypot(px - cx, py - cy));
               });
}

void Canvas::stroke_circle(float cx, float cy, float radius, float width, Color c) {
    fill_shape(static_cast<int>(cx - radius - 1), static_cast<int>(cy - radius - 1), static_cast<int>(cx + radius + 2),
               static_cast<int>(cy + radius + 2), c, [&](float px, float py) {
                   const float d = std::fabs(std::hypot(px - cx, py - cy) - (radius - width / 2)) - width / 2;
                   return clamp01(0.5f - d);
               });
}

void Canvas::line(float x0, float y0, float x1, float y1, float width, Color c) {
    const float hw = width / 2;
    const float dx = x1 - x0, dy = y1 - y0;
    const float len2 = dx * dx + dy * dy;
    fill_shape(static_cast<int>(std::min(x0, x1) - hw - 1), static_cast<int>(std::min(y0, y1) - hw - 1),
               static_cast<int>(std::max(x0, x1) + hw + 2), static_cast<int>(std::max(y0, y1) + hw + 2), c,
               [&](float px, float py) {
                   float t = len2 > 0 ? ((px - x0) * dx + (py - y0) * dy) / len2 : 0;
                   t = clamp01(t);
                   const float d = std::hypot(px - (x0 + t * dx), py - (y0 + t * dy)) - hw;
                   return clamp01(0.5f - d);
               });
}

void Canvas::fill_triangle(float x0, float y0, float x1, float y1, float x2, float y2, Color c) {
    // Signed distances to the three edges (counter-clockwise or clockwise).
    const float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
    const float s = area < 0 ? -1.0f : 1.0f;
    auto edge = [&](float ax, float ay, float bx, float by, float px, float py) {
        const float ex = bx - ax, ey = by - ay;
        const float len = std::hypot(ex, ey);
        return s * ((px - ax) * ey - (py - ay) * ex) / (len > 0 ? len : 1);
    };
    fill_shape(static_cast<int>(std::min({x0, x1, x2}) - 1), static_cast<int>(std::min({y0, y1, y2}) - 1),
               static_cast<int>(std::max({x0, x1, x2}) + 2), static_cast<int>(std::max({y0, y1, y2}) + 2), c,
               [&](float px, float py) {
                   const float d = std::max({edge(x0, y0, x1, y1, px, py), edge(x1, y1, x2, y2, px, py),
                                             edge(x2, y2, x0, y0, px, py)});
                   return clamp01(0.5f - d);
               });
}

int Canvas::text(const Font& f, int x, int baseline, std::string_view s, Color c, int max_width) {
    const int start = x;
    const int limit = max_width >= (1 << 29) ? (1 << 30) : x + max_width;
    const Font::Glyph& dots = f.glyph(0x2026);
    const uint32_t ca = c >> 24;
    const int tab = f.char_width() * 4;
    // Fast reject: entire line outside the clip vertically
    if (baseline - f.ascent() >= clip_.bottom() || baseline + f.descent() <= clip_.y) return x;
    // Does the rest of the text, from byte i at pen position x, fit?
    auto rest_fits = [&](size_t i, int px) {
        for (size_t k = i; k < s.size();) {
            const uint32_t cp = next_codepoint(s, k);
            px = cp == '\t' ? start + ((px - start) / tab + 1) * tab : px + f.glyph(cp).adv;
            if (px > limit) return false;
        }
        return true;
    };
    for (size_t i = 0; i < s.size();) {
        const size_t at = i;
        const uint32_t cp = next_codepoint(s, i);
        if (cp == '\t') {
            x = start + ((x - start) / tab + 1) * tab;
            continue;
        }
        const Font::Glyph* g = &f.glyph(cp < 0x20 ? uint32_t('?') : cp);
        if (x + g->adv + dots.adv > limit && !rest_fits(at, x)) {
            // Too long: end with an ellipsis instead.
            if (x + dots.adv > limit) break;
            g = &dots;
            i = s.size();
        }
        if (x >= clip_.right()) break;
        const int gx = x + g->x0, gy = baseline + g->y0;
        if (gx + g->w > clip_.x) {
            for (int yy = 0; yy < g->h; ++yy) {
                const int py = gy + yy;
                if (py < clip_.y || py >= clip_.bottom()) continue;
                uint32_t* row = px_.data() + static_cast<size_t>(py) * w_;
                const uint8_t* src = g->alpha + yy * g->w;
                for (int xx = 0; xx < g->w; ++xx) {
                    const int px = gx + xx;
                    if (px < clip_.x || px >= clip_.right()) continue;
                    const uint32_t a = (src[xx] * ca + 127) / 255;
                    if (a == 0) continue;
                    row[px] = a >= 255 ? (c & 0xFFFFFF) : blend_px(row[px], c, a);
                }
            }
        }
        x += g->adv;
    }
    return x;
}

int Canvas::text_in(const Font& f, const Rect& r, std::string_view s, Color c, int align) {
    const int baseline = r.y + (r.h - (f.ascent() + f.descent())) / 2 + f.ascent();
    int x = r.x;
    if (align != 0) {
        const int w = f.width(s);
        if (w < r.w) x = align == 1 ? r.x + (r.w - w) / 2 : r.right() - w;
    }
    return text(f, x, baseline, s, c, r.right() - x);
}

// ===========================================================================
// PNG / ICO encoding (deflate with fixed Huffman codes + simple LZ77)
// ===========================================================================

namespace {

uint32_t crc32(const uint8_t* p, size_t n, uint32_t crc = 0) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

struct BitWriter {
    std::vector<uint8_t>& out;
    uint32_t acc = 0;
    int bits = 0;
    void put(uint32_t v, int n) { // LSB first
        acc |= v << bits;
        bits += n;
        while (bits >= 8) {
            out.push_back(static_cast<uint8_t>(acc));
            acc >>= 8;
            bits -= 8;
        }
    }
    void put_rev(uint32_t code, int n) { // Huffman codes go MSB first
        uint32_t r = 0;
        for (int i = 0; i < n; ++i) r |= ((code >> i) & 1) << (n - 1 - i);
        put(r, n);
    }
    void flush() {
        if (bits) out.push_back(static_cast<uint8_t>(acc));
        acc = 0;
        bits = 0;
    }
};

void fixed_lit(BitWriter& bw, int v) {
    if (v < 144) bw.put_rev(0x30 + v, 8);
    else if (v < 256) bw.put_rev(0x190 + v - 144, 9);
    else if (v < 280) bw.put_rev(v - 256, 7);
    else bw.put_rev(0xC0 + v - 280, 8);
}

void deflate_fixed(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {
    static const int len_base[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                   35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const int len_extra[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const int dist_base[] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const int dist_extra[] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    BitWriter bw{out};
    bw.put(1, 1); // final block
    bw.put(1, 2); // fixed Huffman
    constexpr int kHashBits = 15;
    std::vector<int> head(1 << kHashBits, -1);
    auto hash = [&](size_t i) {
        return ((in[i] << 10) ^ (in[i + 1] << 5) ^ in[i + 2]) & ((1 << kHashBits) - 1);
    };
    size_t i = 0;
    const size_t n = in.size();
    while (i < n) {
        int best_len = 0, best_dist = 0;
        if (i + 3 <= n) {
            const int h = hash(i);
            const int cand = head[h];
            head[h] = static_cast<int>(i);
            if (cand >= 0 && i - cand <= 32768) {
                size_t l = 0;
                while (l < 258 && i + l < n && in[cand + l] == in[i + l]) ++l;
                if (l >= 3) {
                    best_len = static_cast<int>(l);
                    best_dist = static_cast<int>(i - cand);
                }
            }
        }
        if (best_len >= 3) {
            int li = 0;
            while (li < 28 && len_base[li + 1] <= best_len) ++li;
            fixed_lit(bw, 257 + li);
            if (len_extra[li]) bw.put(best_len - len_base[li], len_extra[li]);
            int di = 0;
            while (di < 29 && dist_base[di + 1] <= best_dist) ++di;
            bw.put_rev(di, 5);
            if (dist_extra[di]) bw.put(best_dist - dist_base[di], dist_extra[di]);
            for (int k = 1; k < best_len && i + k + 3 <= n; ++k) head[hash(i + k)] = static_cast<int>(i + k);
            i += best_len;
        } else {
            fixed_lit(bw, in[i]);
            ++i;
        }
    }
    fixed_lit(bw, 256);
    bw.flush();
}

void put32be(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x >> 24));
    v.push_back(static_cast<uint8_t>(x >> 16));
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

void chunk(std::vector<uint8_t>& png, const char* type, const std::vector<uint8_t>& data) {
    put32be(png, static_cast<uint32_t>(data.size()));
    std::vector<uint8_t> td(type, type + 4);
    td.insert(td.end(), data.begin(), data.end());
    png.insert(png.end(), td.begin(), td.end());
    put32be(png, crc32(td.data(), td.size()));
}

} // anonymous namespace

std::vector<uint8_t> encode_png(const uint32_t* px, int w, int h, bool with_alpha) {
    const int bpp = with_alpha ? 4 : 3;
    std::vector<uint8_t> raw;
    raw.reserve(static_cast<size_t>(h) * (w * bpp + 1));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0); // filter: none
        for (int x = 0; x < w; ++x) {
            const uint32_t p = px[static_cast<size_t>(y) * w + x];
            raw.push_back(static_cast<uint8_t>(p >> 16));
            raw.push_back(static_cast<uint8_t>(p >> 8));
            raw.push_back(static_cast<uint8_t>(p));
            if (with_alpha) raw.push_back(static_cast<uint8_t>(p >> 24));
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    deflate_fixed(raw, z);
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    put32be(z, (b << 16) | a);

    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    std::vector<uint8_t> ihdr;
    put32be(ihdr, static_cast<uint32_t>(w));
    put32be(ihdr, static_cast<uint32_t>(h));
    ihdr.push_back(8);
    ihdr.push_back(with_alpha ? 6 : 2);
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    chunk(png, "IHDR", ihdr);
    chunk(png, "IDAT", z);
    chunk(png, "IEND", {});
    return png;
}

std::vector<uint8_t> encode_ico(const std::vector<std::pair<int, std::vector<uint32_t>>>& images) {
    // 256 px as PNG (Vista+), smaller sizes as classic 32-bit DIBs, which
    // every icon reader understands.
    std::vector<std::vector<uint8_t>> pngs;
    for (const auto& [size, px] : images) {
        if (size >= 256) {
            pngs.push_back(encode_png(px.data(), size, size, true));
            continue;
        }
        std::vector<uint8_t> d;
        auto le32 = [&](uint32_t v) {
            for (int k = 0; k < 4; ++k) d.push_back(static_cast<uint8_t>(v >> (8 * k)));
        };
        le32(40);                                  // BITMAPINFOHEADER
        le32(static_cast<uint32_t>(size));
        le32(static_cast<uint32_t>(size * 2));     // XOR + AND mask
        d.push_back(1), d.push_back(0);            // planes
        d.push_back(32), d.push_back(0);           // bpp
        for (int k = 0; k < 6; ++k) le32(0);       // BI_RGB, sizes, colors
        for (int y = size - 1; y >= 0; --y) {      // bottom-up BGRA
            for (int x = 0; x < size; ++x) le32(px[static_cast<size_t>(y) * size + x]);
        }
        const int mask_row = ((size + 31) / 32) * 4;
        d.insert(d.end(), static_cast<size_t>(mask_row) * size, 0); // alpha decides
        pngs.push_back(std::move(d));
    }
    std::vector<uint8_t> ico = {0, 0, 1, 0, static_cast<uint8_t>(images.size()), 0};
    uint32_t offset = 6 + 16 * static_cast<uint32_t>(images.size());
    auto put16 = [&](uint16_t v) {
        ico.push_back(static_cast<uint8_t>(v));
        ico.push_back(static_cast<uint8_t>(v >> 8));
    };
    auto put32 = [&](uint32_t v) {
        put16(static_cast<uint16_t>(v));
        put16(static_cast<uint16_t>(v >> 16));
    };
    for (size_t i = 0; i < images.size(); ++i) {
        const int s = images[i].first;
        ico.push_back(static_cast<uint8_t>(s >= 256 ? 0 : s));
        ico.push_back(static_cast<uint8_t>(s >= 256 ? 0 : s));
        ico.push_back(0);
        ico.push_back(0);
        put16(1);
        put16(32);
        put32(static_cast<uint32_t>(pngs[i].size()));
        put32(offset);
        offset += static_cast<uint32_t>(pngs[i].size());
    }
    for (const auto& p : pngs) ico.insert(ico.end(), p.begin(), p.end());
    return ico;
}

bool Canvas::save_png(const std::string& path) const {
    const std::vector<uint8_t> png = encode_png(px_.data(), w_, h_, false);
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
    std::fclose(f);
    return ok;
}

} // namespace fastlog::gui
