#include "ui.hpp"

#include <algorithm>
#include <cmath>

namespace fastlog::gui {

void Ui::begin(Canvas& canvas, const Input& input, int scale_percent) {
    c = &canvas;
    in = input;
    scale = scale_percent;
    hot = 0;
    cursor = Cursor::Arrow;
    block = false;
    tooltip_.clear();
}

bool Ui::clicked(Id id, const Rect& r) {
    const bool over = hovering(r);
    if (over) hot = id;
    if (over && in.pressed) active = id;
    if (active == id && in.released) {
        active = 0;
        return over;
    }
    return false;
}

bool Ui::button(Id id, const Rect& r, const std::string& label, ButtonKind kind,
                void (*icon)(Canvas&, const Rect&, Color)) {
    const bool res = clicked(id, r);
    const bool over = hovering(r);
    const bool pressed = active == id && over;
    if (over) cursor = Cursor::Hand;
    Color bg, fg = t.text, border = 0;
    switch (kind) {
        case ButtonKind::Primary:
            bg = pressed ? mix(t.accent, rgb(0), 0.2f) : over ? mix(t.accent, rgb(0xFFFFFF), 0.12f) : t.accent;
            fg = rgb(0xFFFFFF);
            break;
        case ButtonKind::Ghost:
            bg = pressed ? t.raised : over ? t.hover : 0;
            fg = over ? t.text : t.dim;
            break;
        default:
            bg = pressed ? t.border : over ? t.raised : t.panel2;
            border = t.border;
    }
    const float rad = static_cast<float>(sc(6));
    if (bg >> 24) c->fill_round_rect(r, rad, bg);
    if (border) c->stroke_round_rect(r, rad, 1.0f, border);
    const Font& f = sans();
    int tw = f.width(label);
    const int isz = icon ? sc(16) : 0;
    const int gap = icon && !label.empty() ? sc(7) : 0;
    int x = r.x + (r.w - (tw + isz + gap)) / 2;
    if (icon) {
        icon(*c, {x, r.y + (r.h - isz) / 2, isz, isz}, fg);
        x += isz + gap;
    }
    if (!label.empty()) c->text_in(f, {x, r.y, r.right() - x, r.h}, label, fg);
    return res;
}

bool Ui::chip(Id id, const Rect& r, const std::string& label, bool on, Color dot) {
    const bool res = clicked(id, r);
    const bool over = hovering(r);
    if (over) cursor = Cursor::Hand;
    const float rad = r.h / 2.0f;
    if (on) {
        c->fill_round_rect(r, rad, mix(t.accent, t.panel, 0.72f));
        c->stroke_round_rect(r, rad, 1.0f, mix(t.accent, t.panel, 0.25f));
    } else {
        c->fill_round_rect(r, rad, over ? t.raised : t.panel2);
        c->stroke_round_rect(r, rad, 1.0f, t.border);
    }
    const Font& f = sans();
    const int dot_w = dot ? sc(12) : 0;
    const int tw = f.width(label) + dot_w;
    int x = r.x + (r.w - tw) / 2;
    if (dot) {
        c->fill_circle(x + sc(3.5f), r.y + r.h / 2.0f, sc(3.5f), dot);
        x += dot_w;
    }
    c->text_in(f, {x, r.y, r.right() - x, r.h}, label, on ? t.text : t.dim);
    return res;
}

bool Ui::text_field(Id id, const Rect& r, TextField& f, const std::string& placeholder,
                    void (*icon)(Canvas&, const Rect&, Color)) {
    const bool over = hovering(r);
    if (over) cursor = Cursor::IBeam;
    if (over && in.pressed) {
        focus = id;
        f.cursor = f.text.size();
    } else if (in.pressed && focus == id && !over && !block) {
        focus = 0;
    }
    const bool focused = focus == id;
    bool submitted = false;

    if (focused && !block) {
        auto prev_char = [&](size_t i) {
            if (i == 0) return i;
            --i;
            while (i > 0 && (static_cast<unsigned char>(f.text[i]) & 0xC0) == 0x80) --i;
            return i;
        };
        auto next_char = [&](size_t i) {
            if (i >= f.text.size()) return f.text.size();
            ++i;
            while (i < f.text.size() && (static_cast<unsigned char>(f.text[i]) & 0xC0) == 0x80) ++i;
            return i;
        };
        auto insert = [&](const std::string& s) {
            if (f.select_all) {
                f.text.clear();
                f.cursor = 0;
                f.select_all = false;
            }
            f.text.insert(f.cursor, s);
            f.cursor += s.size();
        };
        if (!in.text.empty() && !in.text_consumed) {
            std::string clean;
            for (char ch : in.text) {
                if (static_cast<unsigned char>(ch) >= 0x20 || ch < 0) clean += ch;
            }
            insert(clean);
            in.text_consumed = true;
        }
        for (auto& e : in.keys) {
            if (e.consumed) continue;
            const bool ctrl = e.mods & kModCtrl;
            bool used = true;
            switch (e.key) {
                case Key::Backspace:
                    if (f.select_all) {
                        f.text.clear();
                        f.cursor = 0;
                        f.select_all = false;
                    } else if (ctrl) {
                        size_t i = f.cursor;
                        while (i > 0 && f.text[i - 1] == ' ') --i;
                        while (i > 0 && f.text[i - 1] != ' ') --i;
                        f.text.erase(i, f.cursor - i);
                        f.cursor = i;
                    } else if (f.cursor > 0) {
                        const size_t p = prev_char(f.cursor);
                        f.text.erase(p, f.cursor - p);
                        f.cursor = p;
                    }
                    break;
                case Key::Delete:
                    if (f.select_all) {
                        f.text.clear();
                        f.cursor = 0;
                        f.select_all = false;
                    } else if (f.cursor < f.text.size()) {
                        f.text.erase(f.cursor, next_char(f.cursor) - f.cursor);
                    }
                    break;
                case Key::Left: f.cursor = prev_char(f.cursor); f.select_all = false; break;
                case Key::Right: f.cursor = next_char(f.cursor); f.select_all = false; break;
                case Key::Home: f.cursor = 0; f.select_all = false; break;
                case Key::End: f.cursor = f.text.size(); f.select_all = false; break;
                case Key::Enter: submitted = true; break;
                default:
                    if (ctrl && e.key == static_cast<Key>('A')) {
                        f.select_all = !f.text.empty();
                    } else if (ctrl && e.key == static_cast<Key>('V') && get_clipboard) {
                        std::string s = get_clipboard();
                        const size_t nl = s.find_first_of("\r\n");
                        if (nl != std::string::npos) s.resize(nl);
                        insert(s);
                    } else if (ctrl && e.key == static_cast<Key>('C') && set_clipboard && !f.secret) {
                        set_clipboard(f.text);
                    } else {
                        used = false;
                    }
            }
            if (used) e.consumed = true;
        }
    }

    const float rad = static_cast<float>(sc(7));
    c->fill_round_rect(r, rad, focused ? t.panel : t.panel2);
    c->stroke_round_rect(r, rad, focused ? 1.5f : 1.0f, focused ? t.accent : (over ? t.faint : t.border));
    int x = r.x + sc(10);
    if (icon) {
        const int isz = sc(16);
        icon(*c, {x, r.y + (r.h - isz) / 2, isz, isz}, focused ? t.accent : t.faint);
        x += isz + sc(8);
    }
    const Rect tr{x, r.y, r.right() - x - sc(8), r.h};
    c->push_clip(tr);
    const Font& fnt = sans();
    TextField masked;
    const TextField& shown = f.secret ? masked : f;
    if (f.secret) { // one dot per character
        size_t chars = 0, before = 0;
        for (size_t i = 0; i < f.text.size(); ++i) {
            if ((static_cast<unsigned char>(f.text[i]) & 0xC0) == 0x80) continue;
            ++chars;
            if (i < f.cursor) ++before;
        }
        for (size_t i = 0; i < chars; ++i) masked.text += "\xE2\x80\xA2";
        masked.cursor = before * 3;
        masked.select_all = f.select_all;
    }
    if (shown.text.empty()) {
        c->text_in(fnt, tr, placeholder, t.faint);
        if (focused) c->fill_rect({x, r.y + sc(7), std::max(1, sc(1.5f)), r.h - sc(14)}, t.accent);
    } else {
        const int baseline = r.y + (r.h - (fnt.ascent() + fnt.descent())) / 2 + fnt.ascent();
        const int cx_text = fnt.width(std::string_view(shown.text).substr(0, shown.cursor));
        const int shift = std::max(0, cx_text - (tr.w - sc(4))); // keep the cursor visible
        if (shown.select_all && focused) {
            c->fill_rect({x - shift, r.y + sc(6), fnt.width(shown.text), r.h - sc(12)}, t.selection);
        }
        c->text(fnt, x - shift, baseline, shown.text, t.text);
        if (focused && !shown.select_all) c->fill_rect({x - shift + cx_text, r.y + sc(7), std::max(1, sc(1.5f)), r.h - sc(14)}, t.accent);
    }
    c->pop_clip();
    return submitted;
}

void Ui::scrollbar(Id id, const Rect& track, double& pos, double total, double visible) {
    if (total <= visible || track.h <= 0) {
        pos = 0;
        return;
    }
    const double max_pos = total - visible;
    const int thumb_h = std::max(sc(28), static_cast<int>(track.h * visible / total));
    const int range = track.h - thumb_h;
    const int ty = track.y + static_cast<int>(range * (pos / max_pos));
    const Rect thumb{track.x, ty, track.w, thumb_h};
    const bool over = hovering(track);
    if (over && in.pressed) {
        active = id;
        if (!thumb.contains(in.mx, in.my)) { // jump so the thumb centers on the click
            pos = std::clamp((in.my - track.y - thumb_h / 2.0) / std::max(1, range) * max_pos, 0.0, max_pos);
        }
        drag_start_pos_ = pos;
        drag_start_y_ = in.my;
    }
    if (active == id) {
        if (in.down) {
            pos = std::clamp(drag_start_pos_ + (in.my - drag_start_y_) / static_cast<double>(std::max(1, range)) * max_pos,
                             0.0, max_pos);
        }
        if (in.released) active = 0;
    }
    const int ty2 = track.y + static_cast<int>(range * (pos / max_pos));
    const Color col = active == id ? t.dim : over ? t.faint : t.border;
    c->fill_round_rect({track.x + track.w / 4, ty2, track.w / 2, thumb_h}, track.w / 4.0f, col);
}

void Ui::end() {
    if (!tooltip_.empty() && in.mx >= 0) {
        const Font& f = sans();
        const int w = f.width(tooltip_) + sc(16), h = sc(26);
        int x = in.mx + sc(12), y = in.my + sc(18);
        x = std::min(x, c->width() - w - sc(4));
        y = std::min(y, c->height() - h - sc(4));
        const Rect r{x, y, w, h};
        c->fill_round_rect(r, sc(5), t.raised);
        c->stroke_round_rect(r, sc(5), 1.0f, t.border);
        c->text_in(f, r.inset(sc(8), 0), tooltip_, t.text);
    }
}

// ===========================================================================
// Icons
// ===========================================================================

namespace icons {

void logo(Canvas& c, const Rect& r) {
    const float s = r.w / 32.0f;
    c.fill_round_rect_gradient(r, 8 * s, rgb(0x5B8CFF), rgb(0x8B5CF6));
    const Color white = rgb(0xFFFFFF);
    const float x = r.x + 8 * s;
    c.line(x, r.y + 10 * s, x + 16 * s, r.y + 10 * s, 3 * s, white);
    c.line(x, r.y + 16 * s, x + 10 * s, r.y + 16 * s, 3 * s, white);
    c.fill_circle(x + 15.5f * s, r.y + 16 * s, 2.3f * s, rgb(0xFFB547));
    c.line(x, r.y + 22 * s, x + 13 * s, r.y + 22 * s, 3 * s, with_alpha(white, 200));
}

void search(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    c.stroke_circle(r.x + 6.8f * s, r.y + 6.8f * s, 5.2f * s, 1.6f * s, col);
    c.line(r.x + 10.6f * s, r.y + 10.6f * s, r.x + 14.5f * s, r.y + 14.5f * s, 1.8f * s, col);
}

void file(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    const float x0 = r.x + 3 * s, y0 = r.y + 1.5f * s, x1 = r.x + 13 * s, y1 = r.y + 14.5f * s, fold = 4 * s;
    c.line(x0, y0, x1 - fold, y0, 1.4f * s, col);
    c.line(x1 - fold, y0, x1, y0 + fold, 1.4f * s, col);
    c.line(x1, y0 + fold, x1, y1, 1.4f * s, col);
    c.line(x1, y1, x0, y1, 1.4f * s, col);
    c.line(x0, y1, x0, y0, 1.4f * s, col);
    c.line(x0 + 2.5f * s, y0 + 6.5f * s, x1 - 2.5f * s, y0 + 6.5f * s, 1.2f * s, col);
    c.line(x0 + 2.5f * s, y0 + 9.5f * s, x1 - 3.5f * s, y0 + 9.5f * s, 1.2f * s, col);
}

void folder(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    c.fill_round_rect({static_cast<int>(r.x + 1.5f * s), static_cast<int>(r.y + 2.5f * s), static_cast<int>(6 * s),
                       static_cast<int>(4 * s)},
                      1.2f * s, col);
    c.fill_round_rect({static_cast<int>(r.x + 1.5f * s), static_cast<int>(r.y + 4.5f * s), static_cast<int>(13 * s),
                       static_cast<int>(9.5f * s)},
                      1.6f * s, col);
}

void reload(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    const float cx = r.x + 8 * s, cy = r.y + 8.5f * s, rad = 5.2f * s;
    for (int i = 0; i < 28; ++i) { // arc from 40deg to 330deg
        const float a0 = (40 + i * 10.5f) * 3.14159f / 180, a1 = (40 + (i + 1) * 10.5f) * 3.14159f / 180;
        c.line(cx + rad * std::cos(a0), cy - rad * std::sin(a0), cx + rad * std::cos(a1), cy - rad * std::sin(a1),
               1.6f * s, col);
    }
    const float ax = cx + rad * std::cos(0.7f), ay = cy - rad * std::sin(0.7f);
    c.fill_triangle(ax - 3.2f * s, ay - 2.6f * s, ax + 2.6f * s, ay - 1.6f * s, ax + 0.6f * s, ay + 3.4f * s, col);
}

void copy(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    c.stroke_round_rect({static_cast<int>(r.x + 5 * s), static_cast<int>(r.y + 5 * s), static_cast<int>(9 * s),
                         static_cast<int>(9.5f * s)},
                        2 * s, 1.4f * s, col);
    c.line(r.x + 2.5f * s, r.y + 10.5f * s, r.x + 2.5f * s, r.y + 3.5f * s, 1.4f * s, col);
    c.line(r.x + 3.5f * s, r.y + 2.5f * s, r.x + 10 * s, r.y + 2.5f * s, 1.4f * s, col);
}

void close(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    c.line(r.x + 4 * s, r.y + 4 * s, r.x + 12 * s, r.y + 12 * s, 1.6f * s, col);
    c.line(r.x + 12 * s, r.y + 4 * s, r.x + 4 * s, r.y + 12 * s, 1.6f * s, col);
}

void up(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    c.line(r.x + 8 * s, r.y + 13 * s, r.x + 8 * s, r.y + 3.5f * s, 1.6f * s, col);
    c.line(r.x + 3.5f * s, r.y + 8 * s, r.x + 8 * s, r.y + 3.5f * s, 1.6f * s, col);
    c.line(r.x + 12.5f * s, r.y + 8 * s, r.x + 8 * s, r.y + 3.5f * s, 1.6f * s, col);
}

// Arrow down into a tray.
void save(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    c.line(r.x + 8 * s, r.y + 2 * s, r.x + 8 * s, r.y + 10 * s, 1.6f * s, col);
    c.line(r.x + 4.5f * s, r.y + 6.5f * s, r.x + 8 * s, r.y + 10 * s, 1.6f * s, col);
    c.line(r.x + 11.5f * s, r.y + 6.5f * s, r.x + 8 * s, r.y + 10 * s, 1.6f * s, col);
    c.line(r.x + 2.5f * s, r.y + 10.5f * s, r.x + 2.5f * s, r.y + 13.5f * s, 1.4f * s, col);
    c.line(r.x + 2.5f * s, r.y + 13.5f * s, r.x + 13.5f * s, r.y + 13.5f * s, 1.4f * s, col);
    c.line(r.x + 13.5f * s, r.y + 13.5f * s, r.x + 13.5f * s, r.y + 10.5f * s, 1.4f * s, col);
}

// Ribbon with a notch.
void bookmark(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    const float x0 = r.x + 4 * s, x1 = r.x + 12 * s, y0 = r.y + 2 * s, y1 = r.y + 14 * s, ym = r.y + 10.5f * s;
    c.fill_triangle(x0, y0, x1, y0, x1, y1, col);
    c.fill_triangle(x0, y0, x1, y1, r.x + 8 * s, ym, col);
    c.fill_triangle(x0, y0, r.x + 8 * s, ym, x0, y1, col);
}

// Dot with two waves: "live".
void server(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    for (int k = 0; k < 2; ++k) { // two stacked units, each with a status light
        const float y = r.y + (2 + k * 6.5f) * s;
        c.stroke_round_rect({static_cast<int>(r.x + 2 * s), static_cast<int>(y), static_cast<int>(12 * s),
                             static_cast<int>(5 * s)},
                            1.2f * s, 1.3f * s, col);
        c.fill_circle(r.x + 5 * s, y + 2.5f * s, 0.9f * s, col);
        c.line(r.x + 8 * s, y + 2.5f * s, r.x + 11.5f * s, y + 2.5f * s, 1.1f * s, col);
    }
}

void live(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    c.fill_circle(r.x + 8 * s, r.y + 8 * s, 2 * s, col);
    c.line(r.x + 4.5f * s, r.y + 4.5f * s, r.x + 3 * s, r.y + 8 * s, 1.3f * s, col);
    c.line(r.x + 3 * s, r.y + 8 * s, r.x + 4.5f * s, r.y + 11.5f * s, 1.3f * s, col);
    c.line(r.x + 11.5f * s, r.y + 4.5f * s, r.x + 13 * s, r.y + 8 * s, 1.3f * s, col);
    c.line(r.x + 13 * s, r.y + 8 * s, r.x + 11.5f * s, r.y + 11.5f * s, 1.3f * s, col);
}

void warning(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    c.fill_triangle(r.x + 8 * s, r.y + 1.5f * s, r.x + 15 * s, r.y + 14 * s, r.x + 1 * s, r.y + 14 * s, col);
    c.line(r.x + 8 * s, r.y + 6 * s, r.x + 8 * s, r.y + 9.5f * s, 1.6f * s, rgb(0x151820));
    c.fill_circle(r.x + 8 * s, r.y + 11.8f * s, 0.95f * s, rgb(0x151820));
}

void error(Canvas& c, const Rect& r, Color col) {
    const float s = r.w / 16.0f;
    c.fill_circle(r.x + 8 * s, r.y + 8 * s, 7 * s, col);
    c.line(r.x + 5.5f * s, r.y + 5.5f * s, r.x + 10.5f * s, r.y + 10.5f * s, 1.6f * s, rgb(0x151820));
    c.line(r.x + 10.5f * s, r.y + 5.5f * s, r.x + 5.5f * s, r.y + 10.5f * s, 1.6f * s, rgb(0x151820));
}

void spinner(Canvas& c, const Rect& r, Color col, double t) {
    const float s = r.w / 16.0f;
    const float cx = r.x + 8 * s, cy = r.y + 8 * s, rad = 6 * s;
    const double start = t * 6.0;
    for (int i = 0; i < 20; ++i) {
        const double a0 = start + i * 0.22, a1 = start + (i + 1) * 0.22;
        c.line(cx + rad * static_cast<float>(std::cos(a0)), cy + rad * static_cast<float>(std::sin(a0)),
               cx + rad * static_cast<float>(std::cos(a1)), cy + rad * static_cast<float>(std::sin(a1)), 1.8f * s,
               with_alpha(col, static_cast<uint32_t>(40 + i * 10)));
    }
}

} // namespace icons

} // namespace fastlog::gui
