#pragma once

// What the GUI needs from the operating system: one window that shows a
// pixel buffer and reports input. Implemented per platform:
//   src/platform/windows/window.cpp  Win32 (user32/gdi32)
//   src/platform/linux/window.cpp    X11, speaking the wire protocol over the
//                                    socket itself -- no libX11 needed, so the
//                                    binary links statically and runs on any
//                                    distribution with an X server or XWayland.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace fastlog::gui {

enum class Key : uint32_t {
    None = 0,
    Backspace = 8, Tab = 9, Enter = 13, Escape = 27, Space = 32,
    // Letters and digits use their upper-case ASCII code ('A'..'Z', '0'..'9').
    Left = 0x100, Right, Up, Down, PageUp, PageDown, Home, End, Delete, Insert,
    F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12,
};

enum Mod : uint32_t { kModShift = 1, kModCtrl = 2, kModAlt = 4 };

enum class Cursor { Arrow, IBeam, Hand, ResizeV };

struct Event {
    enum Type { MouseMove, MouseDown, MouseUp, Wheel, KeyDown, Text, Resize, DropFiles, Close, Redraw } type;
    int x = 0, y = 0;   // pixels, client area
    int button = 0;     // 1 left, 2 middle, 3 right
    int clicks = 1;     // 2 = double click
    float wheel = 0;    // +1 = one notch up
    Key key = Key::None;
    uint32_t mods = 0;
    std::string text;   // UTF-8 (Text)
    std::vector<std::string> files; // UTF-8 paths (DropFiles)
};

class Window {
public:
    virtual ~Window() = default;

    // Creates and shows the window; nullptr if no display is available
    // (error says why).
    static std::unique_ptr<Window> create(const std::string& title, int width, int height, std::string& error);

    // Waits up to timeout_ms (-1 = forever) for input and appends it to
    // `out`. Returns false once the window has been closed.
    virtual bool wait(std::vector<Event>& out, int timeout_ms) = 0;
    // Shows w*h pixels (0x00RRGGBB) at the client area's top left.
    virtual void present(const uint32_t* pixels, int w, int h) = 0;
    virtual void client_size(int& w, int& h) = 0;
    // Display scale in percent (100 = 96 dpi).
    virtual int scale_percent() = 0;
    virtual void set_title(const std::string& utf8) = 0;
    virtual void set_cursor(Cursor c) = 0;
    // Window icon (square, 0xAARRGGBB).
    virtual void set_icon(const std::vector<uint32_t>& px, int size) = 0;
    virtual void set_clipboard(const std::string& utf8) = 0;
    virtual std::string clipboard() = 0;
    // Native "open" dialog; "" if cancelled or there is none (then the app
    // shows its own file browser).
    virtual bool has_native_dialogs() = 0;
    virtual std::string open_dialog(bool folder) = 0;
    // Wakes up a wait() from another thread.
    virtual void wake() = 0;

    // Called while the system runs its own loop (Windows: the user drags
    // the window border) so the app can still draw at the new size.
    std::function<void()> on_live_resize;
};

} // namespace fastlog::gui
