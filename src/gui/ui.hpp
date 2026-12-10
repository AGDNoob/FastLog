#pragma once

// A small immediate-mode UI toolkit on top of Canvas: every frame the app
// lays out and draws its widgets, and each widget call also handles the
// input that concerns it (and returns e.g. "was clicked").

#include "canvas.hpp"
#include "window.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace fastlog::gui {

struct Theme {
    Color bg = rgb(0x0E1014);
    Color panel = rgb(0x151820);
    Color panel2 = rgb(0x1B1F29);
    Color raised = rgb(0x222735);
    Color border = rgb(0x2A3040);
    Color text = rgb(0xE6E9F0);
    Color dim = rgb(0x9AA3B5);
    Color faint = rgb(0x5D6578);
    Color accent = rgb(0x4F8CFF);
    Color accent2 = rgb(0x8B5CF6);
    Color fatal = rgb(0xFF3D71);
    Color error = rgb(0xFF5A5F);
    Color warn = rgb(0xFFB547);
    Color info = rgb(0x3CC6B4);
    Color debug = rgb(0x8C95A8);
    Color selection = rgb(0x253456);
    Color hover = rgb(0x1E2330);
    Color hit = rgb(0x6B4E00);
};

struct Input {
    int mx = -1, my = -1;
    bool down = false;      // left button held
    bool pressed = false;   // left button went down this frame
    bool released = false;  // ... went up this frame
    bool right_pressed = false;
    int clicks = 1;
    float wheel = 0;
    uint32_t mods = 0;
    struct KeyEvent {
        Key key;
        uint32_t mods;
        bool consumed = false;
    };
    std::vector<KeyEvent> keys;
    std::string text;       // typed text this frame (UTF-8)
    bool text_consumed = false;

    bool key(Key k, uint32_t mods = 0) { // takes a key press (exact modifiers)
        for (auto& e : keys) {
            if (!e.consumed && e.key == k && (e.mods & (kModCtrl | kModAlt | kModShift)) == mods) {
                e.consumed = true;
                return true;
            }
        }
        return false;
    }
};

struct TextField {
    std::string text;
    size_t cursor = 0; // byte offset
    bool select_all = false; // next typed text replaces everything
    bool secret = false;     // a password: shown as dots, not copied
};

using Id = uint64_t;
inline Id make_id(const char* s, uint64_t n = 0) {
    uint64_t h = 1469598103934665603ull ^ n * 0x9E3779B97F4A7C15ull;
    while (*s) h = (h ^ static_cast<unsigned char>(*s++)) * 1099511628211ull;
    return h | 1;
}

class Ui {
public:
    Theme t;
    Canvas* c = nullptr;
    Input in;
    int scale = 100;
    Id hot = 0, active = 0, focus = 0;
    Cursor cursor = Cursor::Arrow;
    bool block = false;           // input blocked (a modal is open over this layer)
    std::function<std::string()> get_clipboard;
    std::function<void(const std::string&)> set_clipboard;

    void begin(Canvas& canvas, const Input& input, int scale_percent);
    int sc(float v) const { return static_cast<int>(v * scale / 100.0f + 0.5f); }

    const Font& sans() const { return Font::get(FontRole::Sans, scale); }
    const Font& bold() const { return Font::get(FontRole::SansBold, scale); }
    const Font& mono() const { return Font::get(FontRole::Mono, scale); }
    const Font& title() const { return Font::get(FontRole::Title, scale); }

    bool hovering(const Rect& r) const { return !block && r.contains(in.mx, in.my); }
    // Click = press and release on the same widget.
    bool clicked(Id id, const Rect& r);

    enum class ButtonKind { Normal, Primary, Ghost };
    bool button(Id id, const Rect& r, const std::string& label, ButtonKind kind = ButtonKind::Normal,
                void (*icon)(Canvas&, const Rect&, Color) = nullptr);
    bool chip(Id id, const Rect& r, const std::string& label, bool active, Color dot = 0);
    // Returns true when Enter was pressed in it.
    bool text_field(Id id, const Rect& r, TextField& f, const std::string& placeholder,
                    void (*icon)(Canvas&, const Rect&, Color) = nullptr);
    // Vertical scrollbar; `pos` is the first visible item, in [0, total - visible].
    void scrollbar(Id id, const Rect& track, double& pos, double total, double visible);
    void tooltip_text(const std::string& s) { tooltip_ = s; }
    void end();

private:
    std::string tooltip_;
    double drag_start_pos_ = 0;
    int drag_start_y_ = 0;
};

// Vector icons (drawn into r, in color c).
namespace icons {
void logo(Canvas& c, const Rect& r);
void search(Canvas& c, const Rect& r, Color col);
void file(Canvas& c, const Rect& r, Color col);
void folder(Canvas& c, const Rect& r, Color col);
void reload(Canvas& c, const Rect& r, Color col);
void copy(Canvas& c, const Rect& r, Color col);
void close(Canvas& c, const Rect& r, Color col);
void up(Canvas& c, const Rect& r, Color col);
void save(Canvas& c, const Rect& r, Color col);
void bookmark(Canvas& c, const Rect& r, Color col);
void live(Canvas& c, const Rect& r, Color col);
void server(Canvas& c, const Rect& r, Color col);
void warning(Canvas& c, const Rect& r, Color col);
void error(Canvas& c, const Rect& r, Color col);
void spinner(Canvas& c, const Rect& r, Color col, double t);
} // namespace icons

} // namespace fastlog::gui
