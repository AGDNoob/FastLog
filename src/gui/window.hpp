#pragma once

// one window that shows a pixel buffer and reports input. win32 in
// platform/windows, raw X11 in platform/linux

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace fastlog::gui {

enum class Key : uint32_t {
    None = 0,
    Backspace = 8, Tab = 9, Enter = 13, Escape = 27, Space = 32,
    // letters/digits are their uppercase ascii code
    Left = 0x100, Right, Up, Down, PageUp, PageDown, Home, End, Delete, Insert,
    F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12,
};

enum Mod : uint32_t { kModShift = 1, kModCtrl = 2, kModAlt = 4 };

enum class Cursor { Arrow, IBeam, Hand, ResizeV };

struct Event {
    enum Type { MouseMove, MouseDown, MouseUp, Wheel, KeyDown, Text, Resize, DropFiles, Close, Redraw } type;
    int x = 0, y = 0; // client area px
    int button = 0; // 1 left 2 middle 3 right
    int clicks = 1;
    float wheel = 0; // +1 = up
    Key key = Key::None;
    uint32_t mods = 0;
    std::string text;
    std::vector<std::string> files;
};

class Window {
public:
    virtual ~Window() = default;

    // nullptr if there's no display
    static std::unique_ptr<Window> create(const std::string& title, int width, int height, std::string& error);

    // -1 = forever. false once closed
    virtual bool wait(std::vector<Event>& out, int timeout_ms) = 0;
    virtual void present(const uint32_t* pixels, int w, int h) = 0;
    virtual void client_size(int& w, int& h) = 0;
    // 100 = 96 dpi
    virtual int scale_percent() = 0;
    virtual void set_title(const std::string& utf8) = 0;
    virtual void set_cursor(Cursor c) = 0;
    virtual void set_icon(const std::vector<uint32_t>& px, int size) = 0;
    virtual void set_clipboard(const std::string& utf8) = 0;
    virtual std::string clipboard() = 0;
    // "" if cancelled or none (then we show our own browser)
    virtual bool has_native_dialogs() = 0;
    virtual std::string open_dialog(bool folder) = 0;
    virtual void wake() = 0;

    // windows: called while the user drags the border (modal loop)
    std::function<void()> on_live_resize;
};

} // namespace fastlog::gui
