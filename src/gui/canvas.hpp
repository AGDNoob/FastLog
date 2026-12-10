#pragma once

// software renderer into 0x00RRGGBB (works for both DIBs and X11). no gpu,
// same pixels everywhere, free screenshots for tests

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace fastlog::gui {

using Color = uint32_t; // alpha 0xFF = opaque

constexpr Color rgb(uint32_t v) { return 0xFF000000u | v; }
constexpr Color with_alpha(Color c, uint32_t a) { return (c & 0x00FFFFFFu) | (a << 24); }
Color mix(Color a, Color b, float t);

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    int right() const { return x + w; }
    int bottom() const { return y + h; }
    bool contains(int px, int py) const { return px >= x && py >= y && px < x + w && py < y + h; }
    Rect inset(int d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
    Rect inset(int dx, int dy) const { return {x + dx, y + dy, w - 2 * dx, h - 2 * dy}; }
    Rect intersect(const Rect& o) const;
    bool empty() const { return w <= 0 || h <= 0; }
};

// fonts (atlases from tools/fontgen.cpp)

enum class FontRole { Sans = 0, SansBold = 1, Mono = 2, Title = 3 };

class Font {
public:
    struct Glyph {
        int16_t x0, y0;
        uint8_t w, h;
        uint8_t adv;
        const uint8_t* alpha;
    };

    // nearest of 100/125/150/200
    static const Font& get(FontRole role, int scale_percent);

    const Glyph& glyph(uint32_t cp) const;
    int ascent() const { return ascent_; }
    int descent() const { return descent_; }
    int line_height() const { return line_height_; }
    int px() const { return px_; }
    int width(std::string_view utf8) const;
    int char_width() const { return glyph('0').adv; } // monospace

private:
    int px_ = 0, ascent_ = 0, descent_ = 0, line_height_ = 0;
    std::vector<uint8_t> pixels_;
    std::vector<uint32_t> cps_;
    std::vector<Glyph> glyphs_;
    Glyph direct_[0x180] = {}; // fast path
    bool has_direct_[0x180] = {};
    Glyph missing_ = {};
};

// invalid bytes -> U+FFFD, one byte
uint32_t next_codepoint(std::string_view s, size_t& i);

class Canvas {
public:
    void resize(int w, int h);
    int width() const { return w_; }
    int height() const { return h_; }
    const uint32_t* pixels() const { return px_.data(); }
    uint32_t* pixels() { return px_.data(); }

    void push_clip(const Rect& r);
    void pop_clip();
    const Rect& clip() const { return clip_; }

    void clear(Color c);
    void fill_rect(const Rect& r, Color c);
    void fill_round_rect(const Rect& r, float radius, Color c);
    void stroke_round_rect(const Rect& r, float radius, float width, Color c);
    void fill_round_rect_gradient(const Rect& r, float radius, Color top, Color bottom);
    void fill_circle(float cx, float cy, float radius, Color c);
    void stroke_circle(float cx, float cy, float radius, float width, Color c);
    void line(float x0, float y0, float x1, float y1, float width, Color c);
    void fill_triangle(float x0, float y0, float x1, float y1, float x2, float y2, Color c);

    // tabs: next multiple of 4 * char_width. cut with ellipsis past max_width
    int text(const Font& f, int x, int baseline, std::string_view utf8, Color c, int max_width = 1 << 30);
    // align 0 left, 1 center, 2 right
    int text_in(const Font& f, const Rect& r, std::string_view utf8, Color c, int align = 0);

    void blend(int x, int y, Color c, int coverage);

    bool save_png(const std::string& path) const;

private:
    template <class Coverage>
    void fill_shape(int x0, int y0, int x1, int y1, Color c, Coverage cov);

    int w_ = 0, h_ = 0;
    std::vector<uint32_t> px_;
    Rect clip_;
    std::vector<Rect> clip_stack_;
};

std::vector<uint8_t> encode_png(const uint32_t* px, int w, int h, bool with_alpha);
std::vector<uint8_t> encode_ico(const std::vector<std::pair<int, std::vector<uint32_t>>>& images);

} // namespace fastlog::gui
