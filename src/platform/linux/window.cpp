// X11 window for the GUI, speaking the X11 wire protocol directly over the
// display socket. There is no libX11/libxcb dependency: the binary can be
// linked fully statically and runs on any Linux (or BSD) desktop with an X
// server -- Xorg, or XWayland on Wayland desktops, WSLg, X forwarding over
// SSH, VNC servers.
//
// What it implements of the protocol: connection setup with MIT-MAGIC-
// COOKIE-1 authentication (~/.Xauthority), one TrueColor window, PutImage in
// strips below the maximum request size, keyboard mapping (GetKeyboardMap-
// ping) for keys and typed text, the CLIPBOARD selection both ways, cursors
// from the core cursor font, _NET_WM_ICON / _NET_WM_NAME, WM_DELETE_WINDOW
// and XDND version 5 for files dropped from a file manager.

#include "gui/window.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace fastlog::gui {

namespace {

using Packet = std::array<uint8_t, 32>;

uint16_t rd16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }
int16_t rds16(const uint8_t* p) { return static_cast<int16_t>(rd16(p)); }

// Request builder: the client chose little-endian byte order at setup.
struct Req {
    std::vector<uint8_t> b;
    Req(uint8_t opcode, uint8_t data = 0) { b = {opcode, data, 0, 0}; }
    Req& u8(uint8_t v) { b.push_back(v); return *this; }
    Req& u16(uint16_t v) { b.push_back(static_cast<uint8_t>(v)); b.push_back(static_cast<uint8_t>(v >> 8)); return *this; }
    Req& u32(uint32_t v) { u16(static_cast<uint16_t>(v)); return u16(static_cast<uint16_t>(v >> 16)); }
    Req& bytes(const void* p, size_t n) {
        const auto* c = static_cast<const uint8_t*>(p);
        b.insert(b.end(), c, c + n);
        return *this;
    }
    Req& pad() {
        while (b.size() % 4) b.push_back(0);
        return *this;
    }
    // Fills in the length field (4-byte units).
    std::vector<uint8_t>& done() {
        pad();
        const size_t units = b.size() / 4;
        b[2] = static_cast<uint8_t>(units);
        b[3] = static_cast<uint8_t>(units >> 8);
        return b;
    }
};

// Keysym -> Key (non-printing keys and letters/digits for shortcuts).
Key keysym_to_key(uint32_t ks) {
    if (ks >= 'a' && ks <= 'z') return static_cast<Key>(ks - 32);
    if ((ks >= 'A' && ks <= 'Z') || (ks >= '0' && ks <= '9')) return static_cast<Key>(ks);
    if (ks >= 0xffbe && ks <= 0xffc9) return static_cast<Key>(static_cast<uint32_t>(Key::F1) + (ks - 0xffbe));
    switch (ks) {
        case 0xff08: return Key::Backspace;
        case 0xff09: case 0xfe20: return Key::Tab; // Tab, ISO_Left_Tab (Shift+Tab)
        case 0xff0d: case 0xff8d: return Key::Enter;
        case 0xff1b: return Key::Escape;
        case 0x20: return Key::Space;
        case 0xff51: case 0xff96: return Key::Left;
        case 0xff53: case 0xff98: return Key::Right;
        case 0xff52: case 0xff97: return Key::Up;
        case 0xff54: case 0xff99: return Key::Down;
        case 0xff55: case 0xff9a: return Key::PageUp;
        case 0xff56: case 0xff9b: return Key::PageDown;
        case 0xff50: case 0xff95: return Key::Home;
        case 0xff57: case 0xff9c: return Key::End;
        case 0xffff: case 0xff9f: return Key::Delete;
        case 0xff63: case 0xff9e: return Key::Insert;
        default: return Key::None;
    }
}

// Keysym -> Unicode code point for typed text (0 = none).
uint32_t keysym_to_unicode(uint32_t ks) {
    if ((ks >= 0x20 && ks <= 0x7e) || (ks >= 0xa0 && ks <= 0xff)) return ks; // Latin-1 = Unicode
    if ((ks & 0xff000000u) == 0x01000000u) return ks & 0x00ffffffu;           // direct Unicode keysyms
    if (ks >= 0xffb0 && ks <= 0xffb9) return '0' + (ks - 0xffb0);             // keypad digits
    switch (ks) {
        case 0x20ac: return 0x20ac;  // EuroSign
        case 0xffaa: return '*';
        case 0xffab: return '+';
        case 0xffad: return '-';
        case 0xffae: return '.';
        case 0xffaf: return '/';
        case 0xfe50: return '`';     // dead keys: typed as their spacing form
        case 0xfe51: return 0xb4;
        case 0xfe52: return '^';
        case 0xfe53: return '~';
        case 0xfe57: return 0xa8;
        default: return 0;
    }
}

void append_utf8(std::string& s, uint32_t cp) {
    if (cp < 0x80) {
        s += static_cast<char>(cp);
    } else if (cp < 0x800) {
        s += static_cast<char>(0xC0 | cp >> 6);
        s += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        s += static_cast<char>(0xE0 | cp >> 12);
        s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        s += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x110000) {
        s += static_cast<char>(0xF0 | cp >> 18);
        s += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        s += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        s += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

int mask_shift(uint32_t m) {
    if (!m) return 0;
    int s = 0;
    while (!(m & 1)) {
        m >>= 1;
        ++s;
    }
    return s;
}

int mask_bits(uint32_t m) {
    int n = 0;
    for (; m; m &= m - 1) ++n;
    return n;
}

// "file:///home/a%20b/x.log" -> "/home/a b/x.log"
std::string uri_to_path(std::string u) {
    while (!u.empty() && (u.back() == '\r' || u.back() == '\n')) u.pop_back();
    if (u.rfind("file://", 0) != 0) return {};
    u = u.substr(7);
    const size_t slash = u.find('/'); // skip a host name ("file://host/path")
    if (slash == std::string::npos) return {};
    u = u.substr(slash);
    std::string out;
    for (size_t i = 0; i < u.size(); ++i) {
        if (u[i] == '%' && i + 2 < u.size() && isxdigit(static_cast<unsigned char>(u[i + 1])) &&
            isxdigit(static_cast<unsigned char>(u[i + 2]))) {
            out += static_cast<char>(std::stoi(u.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += u[i];
        }
    }
    return out;
}

class X11Window final : public Window {
public:
    ~X11Window() override {
        if (fd_ >= 0) close(fd_);
        if (wake_r_ >= 0) close(wake_r_);
        if (wake_w_ >= 0) close(wake_w_);
    }

    bool init(const std::string& title, int width, int height, std::string& error) {
        if (!connect_display(error)) return false;
        if (pipe(wake_fds_) == 0) {
            wake_r_ = wake_fds_[0];
            wake_w_ = wake_fds_[1];
            fcntl(wake_r_, F_SETFL, O_NONBLOCK);
            fcntl(wake_w_, F_SETFL, O_NONBLOCK);
        }
        scale_ = read_scale();
        load_keymap();

        // all atoms in one round trip
        struct { uint32_t* var; const char* name; } atoms[] = {
            {&a_protocols_, "WM_PROTOCOLS"},
            {&a_delete_, "WM_DELETE_WINDOW"},
            {&a_utf8_, "UTF8_STRING"},
            {&a_net_name_, "_NET_WM_NAME"},
            {&a_net_icon_name_, "_NET_WM_ICON_NAME"},
            {&a_net_icon_, "_NET_WM_ICON"},
            {&a_clipboard_, "CLIPBOARD"},
            {&a_targets_, "TARGETS"},
            {&a_text_, "TEXT"},
            {&a_sel_prop_, "FASTLOG_SELECTION"},
            {&a_xdnd_aware_, "XdndAware"},
            {&a_xdnd_enter_, "XdndEnter"},
            {&a_xdnd_position_, "XdndPosition"},
            {&a_xdnd_status_, "XdndStatus"},
            {&a_xdnd_drop_, "XdndDrop"},
            {&a_xdnd_finished_, "XdndFinished"},
            {&a_xdnd_selection_, "XdndSelection"},
            {&a_xdnd_copy_, "XdndActionCopy"},
            {&a_uri_list_, "text/uri-list"},
            {&a_text_plain_utf8_, "text/plain;charset=utf-8"},
            {&a_net_pid_, "_NET_WM_PID"},
        };
        std::vector<uint32_t> seqs;
        for (const auto& a : atoms) seqs.push_back(send_intern_atom(a.name));
        for (size_t i = 0; i < seqs.size(); ++i) {
            std::vector<uint8_t> rep;
            *atoms[i].var = reply_to(seqs[i], rep) ? rd32(&rep[8]) : 0;
        }

        width_ = std::min<int>(width * scale_ / 100, screen_w_ - 40);
        height_ = std::min<int>(height * scale_ / 100, screen_h_ - 80);
        trace_ = std::getenv("FASTLOG_X11_TRACE") != nullptr;
        if (trace_) {
            std::fprintf(stderr, "x11: screen %dx%d depth %d bpp %d scale %d%% max request %zu window %dx%d\n", screen_w_,
                         screen_h_, depth_, pixmap_bpp_, scale_, max_request_bytes_, width_, height_);
        }

        win_ = new_id();
        const uint32_t events = 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x8000 | 0x20000 | 0x200000 | 0x400000;
        // background-pixel, border-pixel, bit-gravity, event-mask, colormap
        Req r(1, depth_);
        r.u32(win_).u32(root_).u16(static_cast<uint16_t>((screen_w_ - width_) / 2))
            .u16(static_cast<uint16_t>(std::max(0, (screen_h_ - height_) / 2)))
            .u16(static_cast<uint16_t>(width_)).u16(static_cast<uint16_t>(height_)).u16(0).u16(1).u32(visual_)
            .u32(0x2 | 0x8 | 0x10 | 0x800 | 0x2000)
            .u32(to_pixel(0x0E1014)).u32(0).u32(1 /* NorthWest */).u32(events).u32(colormap_);
        send(r.done());

        gc_ = new_id();
        Req g(55);
        g.u32(gc_).u32(win_).u32(0x10000).u32(0); // graphics-exposures off
        send(g.done());

        const uint32_t protos[] = {a_delete_};
        change_property(win_, a_protocols_, 4 /* ATOM */, 32, protos, 1);
        const char wm_class[] = "fastlog\0FastLog";
        change_property(win_, 67 /* WM_CLASS */, 31 /* STRING */, 8, wm_class, sizeof(wm_class));
        const uint32_t xdnd_version = 5;
        change_property(win_, a_xdnd_aware_, 4, 32, &xdnd_version, 1);
        const uint32_t pid = static_cast<uint32_t>(getpid());
        change_property(win_, a_net_pid_, 6 /* CARDINAL */, 32, &pid, 1);
        // WM_NORMAL_HINTS: minimum size
        uint32_t hints[18] = {};
        hints[0] = 1u << 4; // PMinSize
        hints[5] = static_cast<uint32_t>(640 * scale_ / 100);
        hints[6] = static_cast<uint32_t>(420 * scale_ / 100);
        change_property(win_, 40 /* WM_NORMAL_HINTS */, 41 /* WM_SIZE_HINTS */, 32, hints, 18);
        set_title(title);

        open_cursor_font();
        send(Req(8).u32(win_).done()); // MapWindow
        flush();
        if (!sync(error)) return false;
        return true;
    }

    bool wait(std::vector<Event>& out, int timeout_ms) override {
        if (closed_) return false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, timeout_ms));
        flush();
        for (bool first = true;; first = false) {
            while (read_buffered_packet()) {
            }
            while (!pending_events_.empty()) {
                const Packet p = pending_events_.front();
                pending_events_.pop_front();
                handle(p, out);
            }
            if (dead_) {
                out.push_back(Event{Event::Close});
                closed_ = true;
                break;
            }
            if (!out.empty() && !first) break;
            int wait_ms = -1;
            if (timeout_ms >= 0) {
                wait_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                               deadline - std::chrono::steady_clock::now())
                                               .count());
                if (wait_ms < 0) wait_ms = 0;
            }
            if (!out.empty()) wait_ms = 0; // just collect what else is there
            pollfd p[2] = {{fd_, POLLIN, 0}, {wake_r_, POLLIN, 0}};
            const int n = poll(p, wake_r_ >= 0 ? 2 : 1, wait_ms);
            if (n < 0 && errno != EINTR) {
                dead_ = true;
                continue;
            }
            if (n <= 0) {
                if (wait_ms == 0 || (timeout_ms >= 0 && std::chrono::steady_clock::now() >= deadline)) break;
                continue;
            }
            if (wake_r_ >= 0 && (p[1].revents & POLLIN)) {
                char buf[64];
                while (read(wake_r_, buf, sizeof(buf)) > 0) {
                }
                out.push_back(Event{Event::Redraw});
            }
            if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                if (!fill()) dead_ = true;
            }
        }
        flush();
        return true;
    }

    void present(const uint32_t* px, int w, int h) override {
        if (w <= 0 || h <= 0) return;
        const int bpp = pixmap_bpp_;
        const size_t row_bytes = (static_cast<size_t>(w) * bpp / 8 + 3) & ~size_t(3);
        const size_t max_data = max_request_bytes_ - 24;
        const int rows_per = std::max<int>(1, static_cast<int>(max_data / row_bytes));
        std::vector<uint8_t> buf;
        for (int y0 = 0; y0 < h; y0 += rows_per) {
            const int rows = std::min(rows_per, h - y0);
            Req r(72, 2 /* ZPixmap */);
            r.u32(win_).u32(gc_).u16(static_cast<uint16_t>(w)).u16(static_cast<uint16_t>(rows)).u16(0)
                .u16(static_cast<uint16_t>(y0)).u8(0).u8(depth_).u16(0);
            std::vector<uint8_t>& head = r.done();
            const size_t total = head.size() + row_bytes * rows;
            head[2] = 0;
            head[3] = 0;
            const size_t units = total / 4;
            head[2] = static_cast<uint8_t>(units);
            head[3] = static_cast<uint8_t>(units >> 8);
            buf.resize(row_bytes * rows);
            for (int y = 0; y < rows; ++y) {
                convert_row(px + static_cast<size_t>(y0 + y) * w, w, buf.data() + y * row_bytes);
            }
            send(head);
            send_raw(buf.data(), buf.size());
        }
        flush();
    }

    void client_size(int& w, int& h) override {
        w = width_;
        h = height_;
    }

    int scale_percent() override { return scale_; }

    void set_title(const std::string& utf8) override {
        change_property(win_, a_net_name_, a_utf8_, 8, utf8.data(), utf8.size());
        change_property(win_, a_net_icon_name_, a_utf8_, 8, utf8.data(), utf8.size());
        std::string latin; // WM_NAME is Latin-1 for old window managers
        for (unsigned char c : utf8) latin += c < 0x80 ? static_cast<char>(c) : (c & 0xC0) == 0x80 ? '\0' : '?';
        latin.erase(std::remove(latin.begin(), latin.end(), '\0'), latin.end());
        change_property(win_, 39 /* WM_NAME */, 31 /* STRING */, 8, latin.data(), latin.size());
        flush();
    }

    void set_cursor(Cursor c) override {
        if (!cursor_font_) return;
        // glyphs of the standard cursor font
        const uint16_t glyph = c == Cursor::IBeam ? 152 : c == Cursor::Hand ? 60 : c == Cursor::ResizeV ? 116 : 68;
        uint32_t& id = cursors_[static_cast<int>(c)];
        if (!id) {
            id = new_id();
            Req r(94);
            r.u32(id).u32(cursor_font_).u32(cursor_font_).u16(glyph).u16(static_cast<uint16_t>(glyph + 1))
                .u16(0).u16(0).u16(0).u16(0xFFFF).u16(0xFFFF).u16(0xFFFF);
            send(r.done());
        }
        send(Req(2).u32(win_).u32(0x4000).u32(id).done()); // ChangeWindowAttributes: cursor
        flush();
    }

    void set_icon(const std::vector<uint32_t>& px, int size) override {
        std::vector<uint32_t> data;
        data.reserve(px.size() + 2);
        data.push_back(static_cast<uint32_t>(size));
        data.push_back(static_cast<uint32_t>(size));
        data.insert(data.end(), px.begin(), px.end());
        change_property(win_, a_net_icon_, 6 /* CARDINAL */, 32, data.data(), data.size());
        flush();
    }

    void set_clipboard(const std::string& utf8) override {
        clip_ = utf8.substr(0, std::min<size_t>(utf8.size(), max_request_bytes_ - 64));
        send(Req(22).u32(win_).u32(a_clipboard_).u32(0).done()); // SetSelectionOwner
        flush();
        own_clipboard_ = true;
    }

    std::string clipboard() override {
        if (own_clipboard_) return clip_;
        // ConvertSelection, then wait for SelectionNotify
        send(Req(24).u32(win_).u32(a_clipboard_).u32(a_utf8_).u32(a_sel_prop_).u32(0).done());
        flush();
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
        for (;;) {
            for (auto it = pending_events_.begin(); it != pending_events_.end(); ++it) {
                const Packet& p = *it;
                if ((p[0] & 0x7f) == 31 && rd32(&p[12]) == a_clipboard_) {
                    const uint32_t prop = rd32(&p[20]);
                    pending_events_.erase(it);
                    return prop ? take_property(win_, prop) : std::string();
                }
            }
            const int ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count());
            if (ms <= 0) return {};
            pollfd p{fd_, POLLIN, 0};
            if (poll(&p, 1, ms) <= 0) return {};
            if (!fill()) return {};
            while (read_buffered_packet()) {
            }
        }
    }

    bool has_native_dialogs() override { return false; }
    std::string open_dialog(bool) override { return {}; }

    void wake() override {
        if (wake_w_ >= 0) {
            const char c = 1;
            [[maybe_unused]] ssize_t n = write(wake_w_, &c, 1);
        }
    }

private:
    // ------------------------------------------------------------------
    // connection
    // ------------------------------------------------------------------

    bool connect_display(std::string& error) {
        const char* d = std::getenv("DISPLAY");
        if (!d || !*d) {
            error = std::getenv("WAYLAND_DISPLAY") ? "DISPLAY is not set (a Wayland session without XWayland?)"
                                                   : "DISPLAY is not set - no graphical session";
            return false;
        }
        const std::string disp = d;
        const size_t colon = disp.rfind(':');
        if (colon == std::string::npos) {
            error = "cannot parse DISPLAY=" + disp;
            return false;
        }
        std::string host = disp.substr(0, colon);
        const std::string rest = disp.substr(colon + 1);
        display_num_ = std::atoi(rest.c_str());
        const size_t dot = rest.find('.');
        screen_num_ = dot == std::string::npos ? 0 : std::atoi(rest.c_str() + dot + 1);

        if (host.empty() || host == "unix" || host[0] == '/') {
            std::string path = host.size() > 1 && host[0] == '/' ? disp.substr(0, colon) // e.g. macOS launchd socket
                                                                : "/tmp/.X11-unix/X" + std::to_string(display_num_);
            // Linux abstract socket first (works inside some sandboxes), then the file
            if (host.empty() || host == "unix") {
                fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
                sockaddr_un a{};
                a.sun_family = AF_UNIX;
                const std::string abs = path;
                std::memcpy(a.sun_path + 1, abs.data(), std::min(abs.size(), sizeof(a.sun_path) - 2));
                const socklen_t len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + abs.size());
                if (connect(fd_, reinterpret_cast<sockaddr*>(&a), len) != 0) {
                    close(fd_);
                    fd_ = -1;
                }
            }
            if (fd_ < 0) {
                fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
                sockaddr_un a{};
                a.sun_family = AF_UNIX;
                std::strncpy(a.sun_path, path.c_str(), sizeof(a.sun_path) - 1);
                if (connect(fd_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
                    error = "cannot connect to the X server at " + path + ": " + std::strerror(errno);
                    close(fd_);
                    fd_ = -1;
                    return false;
                }
            }
            local_ = true;
        } else {
            if (host == "localhost") host = "127.0.0.1";
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons(static_cast<uint16_t>(6000 + display_num_));
            if (inet_pton(AF_INET, host.c_str(), &a.sin_addr) != 1) {
                error = "DISPLAY host '" + host + "' must be an IP address or localhost";
                return false;
            }
            fd_ = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (connect(fd_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) {
                error = "cannot connect to the X server at " + host + ":" + std::to_string(6000 + display_num_) + ": " +
                        std::strerror(errno);
                return false;
            }
            const int one = 1;
            setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            local_ = host == "127.0.0.1";
        }
        return setup(error);
    }

    // Finds the MIT-MAGIC-COOKIE-1 for this display in the Xauthority file.
    bool find_cookie(std::string& name, std::string& data) {
        std::string path;
        if (const char* x = std::getenv("XAUTHORITY")) path = x;
        else if (const char* h = std::getenv("HOME")) path = std::string(h) + "/.Xauthority";
        if (path.empty()) return false;
        FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return false;
        std::vector<uint8_t> buf;
        uint8_t tmp[4096];
        size_t n;
        while ((n = std::fread(tmp, 1, sizeof(tmp), f)) > 0) buf.insert(buf.end(), tmp, tmp + n);
        std::fclose(f);
        char hostname[256] = {};
        gethostname(hostname, sizeof(hostname) - 1);
        const std::string num = std::to_string(display_num_);
        size_t i = 0;
        auto field = [&](std::string& out) {
            if (i + 2 > buf.size()) return false;
            const size_t len = static_cast<size_t>(buf[i] << 8 | buf[i + 1]); // big-endian
            i += 2;
            if (i + len > buf.size()) return false;
            out.assign(reinterpret_cast<const char*>(&buf[i]), len);
            i += len;
            return true;
        };
        bool found = false;
        while (i + 2 <= buf.size()) {
            const int family = buf[i] << 8 | buf[i + 1];
            i += 2;
            std::string addr, number, nm, dt;
            if (!field(addr) || !field(number) || !field(nm) || !field(dt)) break;
            if (nm != "MIT-MAGIC-COOKIE-1" || (!number.empty() && number != num)) continue;
            const bool exact = family == 65535 || (family == 256 && addr == hostname) ||
                               (family == 0 && addr == std::string("\x7f\x00\x00\x01", 4));
            if (exact || !found) {
                name = nm;
                data = dt;
                found = true;
                if (exact) break;
            }
        }
        return found;
    }

    bool setup(std::string& error) {
        std::string auth_name, auth_data;
        find_cookie(auth_name, auth_data);
        Req r(0x6C /* 'l' little-endian */);
        r.b.resize(1);
        r.u8(0).u16(11).u16(0).u16(static_cast<uint16_t>(auth_name.size())).u16(static_cast<uint16_t>(auth_data.size()))
            .u16(0);
        r.bytes(auth_name.data(), auth_name.size()).pad().bytes(auth_data.data(), auth_data.size()).pad();
        send_raw(r.b.data(), r.b.size()); // not a request: no sequence number
        flush();
        uint8_t head[8];
        if (!read_exact(head, 8)) {
            error = "the X server closed the connection";
            return false;
        }
        std::vector<uint8_t> s(static_cast<size_t>(rd16(head + 6)) * 4);
        if (!read_exact(s.data(), s.size())) {
            error = "the X server closed the connection";
            return false;
        }
        if (head[0] != 1) {
            const size_t len = std::min<size_t>(head[1], s.size());
            error = "the X server refused the connection: " + std::string(reinterpret_cast<char*>(s.data()), len);
            if (len == 0) error += "authentication required (xhost / Xauthority)";
            return false;
        }
        // s starts at byte 8 of the setup reply
        id_base_ = rd32(&s[4]);
        id_mask_ = rd32(&s[8]);
        const uint16_t vendor_len = rd16(&s[16]);
        max_request_bytes_ = static_cast<size_t>(rd16(&s[18])) * 4;
        const int nscreens = s[20], nformats = s[21];
        image_msb_ = s[22] == 1;
        min_keycode_ = s[26];
        max_keycode_ = s[27];
        size_t o = 32 + ((vendor_len + 3) & ~3u);
        std::vector<std::pair<int, int>> formats; // depth, bpp
        for (int i = 0; i < nformats; ++i, o += 8) formats.push_back({s[o], s[o + 1]});
        for (int sc = 0; sc < nscreens; ++sc) {
            const uint8_t* p = &s[o];
            const uint32_t root = rd32(p), cmap = rd32(p + 4);
            const int w = rd16(p + 20), h = rd16(p + 22);
            const uint32_t root_visual = rd32(p + 32);
            const int root_depth = p[38];
            const int ndepths = p[39];
            o += 40;
            for (int d = 0; d < ndepths; ++d) {
                const int depth = s[o];
                const int nvis = rd16(&s[o + 2]);
                o += 8;
                for (int v = 0; v < nvis; ++v, o += 24) {
                    if (sc != screen_num_ || rd32(&s[o]) != root_visual || depth != root_depth) continue;
                    root_ = root;
                    colormap_ = cmap;
                    visual_ = root_visual;
                    depth_ = static_cast<uint8_t>(depth);
                    screen_w_ = w;
                    screen_h_ = h;
                    visual_class_ = s[o + 4];
                    red_mask_ = rd32(&s[o + 8]);
                    green_mask_ = rd32(&s[o + 12]);
                    blue_mask_ = rd32(&s[o + 16]);
                }
            }
        }
        if (!root_) {
            error = "X screen " + std::to_string(screen_num_) + " not found";
            return false;
        }
        if (visual_class_ != 4 /* TrueColor */ && visual_class_ != 5 /* DirectColor */) {
            error = "the X screen is not a true-color display";
            return false;
        }
        for (const auto& [depth, bpp] : formats) {
            if (depth == depth_) pixmap_bpp_ = bpp;
        }
        if (pixmap_bpp_ != 32 && pixmap_bpp_ != 16) {
            error = "unsupported X pixel format (" + std::to_string(pixmap_bpp_) + " bits per pixel)";
            return false;
        }
        rs_ = mask_shift(red_mask_), gs_ = mask_shift(green_mask_), bs_ = mask_shift(blue_mask_);
        rb_ = mask_bits(red_mask_), gb_ = mask_bits(green_mask_), bb_ = mask_bits(blue_mask_);
        fast_pixels_ = pixmap_bpp_ == 32 && !image_msb_ && red_mask_ == 0xFF0000 && green_mask_ == 0xFF00 && blue_mask_ == 0xFF;
        return true;
    }

    uint32_t to_pixel(uint32_t rgb) const {
        const uint32_t r = rgb >> 16 & 0xFF, g = rgb >> 8 & 0xFF, b = rgb & 0xFF;
        return (r >> (8 - rb_)) << rs_ | (g >> (8 - gb_)) << gs_ | (b >> (8 - bb_)) << bs_;
    }

    void convert_row(const uint32_t* src, int w, uint8_t* dst) const {
        if (fast_pixels_) {
            std::memcpy(dst, src, static_cast<size_t>(w) * 4);
            return;
        }
        for (int x = 0; x < w; ++x) {
            const uint32_t p = to_pixel(src[x] & 0xFFFFFF);
            if (pixmap_bpp_ == 32) {
                if (image_msb_) {
                    dst[0] = static_cast<uint8_t>(p >> 24), dst[1] = static_cast<uint8_t>(p >> 16);
                    dst[2] = static_cast<uint8_t>(p >> 8), dst[3] = static_cast<uint8_t>(p);
                } else {
                    std::memcpy(dst, &p, 4);
                }
                dst += 4;
            } else {
                if (image_msb_) dst[0] = static_cast<uint8_t>(p >> 8), dst[1] = static_cast<uint8_t>(p);
                else dst[0] = static_cast<uint8_t>(p), dst[1] = static_cast<uint8_t>(p >> 8);
                dst += 2;
            }
        }
    }

    uint32_t new_id() { return id_base_ | ((++id_next_ * (id_mask_ & -id_mask_)) & id_mask_); }

    // ------------------------------------------------------------------
    // I/O
    // ------------------------------------------------------------------

    void send(const std::vector<uint8_t>& b) {
        ++seq_;
        send_raw(b.data(), b.size());
    }

    void send_raw(const uint8_t* p, size_t n) {
        out_.insert(out_.end(), p, p + n);
        if (out_.size() > (1u << 20)) flush();
    }

    void flush() {
        size_t off = 0;
        while (off < out_.size() && !dead_) {
            const ssize_t n = ::send(fd_, out_.data() + off, out_.size() - off, MSG_NOSIGNAL);
            if (n > 0) {
                off += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                // The server is busy writing to us: read so neither side blocks.
                pollfd p{fd_, POLLOUT | POLLIN, 0};
                poll(&p, 1, 100);
                if (p.revents & POLLIN) fill();
                continue;
            }
            dead_ = true;
        }
        out_.clear();
    }

    // Reads whatever is available into in_ (blocking until at least one byte).
    bool fill() {
        uint8_t tmp[65536];
        for (;;) {
            const ssize_t n = recv(fd_, tmp, sizeof(tmp), 0);
            if (n > 0) {
                in_.insert(in_.end(), tmp, tmp + n);
                return true;
            }
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
    }

    bool read_exact(uint8_t* p, size_t n) {
        while (in_.size() - in_pos_ < n) {
            if (!fill()) return false;
        }
        std::memcpy(p, in_.data() + in_pos_, n);
        in_pos_ += n;
        compact();
        return true;
    }

    void compact() {
        if (in_pos_ > 65536 && in_pos_ * 2 > in_.size()) {
            in_.erase(in_.begin(), in_.begin() + static_cast<std::ptrdiff_t>(in_pos_));
            in_pos_ = 0;
        }
    }

    // Takes one complete packet out of in_ if there is one: events go to
    // pending_events_, replies to replies_. Returns false if incomplete.
    bool read_buffered_packet() {
        const size_t avail = in_.size() - in_pos_;
        if (avail < 32) return false;
        const uint8_t* p = in_.data() + in_pos_;
        size_t len = 32;
        if (p[0] == 1) len += static_cast<size_t>(rd32(p + 4)) * 4; // reply
        if (avail < len) return false;
        if (p[0] == 1) {
            replies_.push_back({rd16(p + 2), std::vector<uint8_t>(p, p + len)});
        } else if (p[0] == 0) {
            errors_.push_back(rd16(p + 2)); // error; sequence number
        } else {
            Packet e;
            std::memcpy(e.data(), p, 32);
            pending_events_.push_back(e);
        }
        in_pos_ += len;
        compact();
        return true;
    }

    // Waits for the reply to the last request sent (or to request `seq`).
    bool reply(std::vector<uint8_t>& out) { return reply_to(seq_, out); }

    bool reply_to(uint32_t seq, std::vector<uint8_t>& out) {
        flush();
        const uint16_t want = static_cast<uint16_t>(seq);
        for (;;) {
            for (auto it = replies_.begin(); it != replies_.end(); ++it) {
                if (it->first == want) {
                    out = std::move(it->second);
                    replies_.erase(it);
                    return true;
                }
            }
            for (auto it = errors_.begin(); it != errors_.end(); ++it) {
                if (*it == want) {
                    errors_.erase(it);
                    return false;
                }
            }
            if (read_buffered_packet()) continue;
            if (!fill()) {
                dead_ = true;
                return false;
            }
        }
    }

    // A round trip, so that errors (e.g. from CreateWindow) show up.
    bool sync(std::string& error) {
        errors_.clear();
        send(Req(43).done()); // GetInputFocus
        std::vector<uint8_t> r;
        if (!reply(r)) {
            error = "lost the connection to the X server";
            return false;
        }
        if (!errors_.empty()) {
            error = "the X server rejected the window";
            return false;
        }
        return true;
    }

    uint32_t send_intern_atom(const std::string& name) {
        Req r(16, 0);
        r.u16(static_cast<uint16_t>(name.size())).u16(0).bytes(name.data(), name.size());
        send(r.done());
        return seq_;
    }

    uint32_t atom(const std::string& name) {
        send_intern_atom(name);
        std::vector<uint8_t> rep;
        return reply(rep) ? rd32(&rep[8]) : 0;
    }

    void change_property(uint32_t win, uint32_t prop, uint32_t type, int format, const void* data, size_t count) {
        const size_t bytes = count * static_cast<size_t>(format / 8);
        Req r(18, 0 /* Replace */);
        r.u32(win).u32(prop).u32(type).u8(static_cast<uint8_t>(format)).u8(0).u16(0).u32(static_cast<uint32_t>(count));
        r.bytes(data, bytes);
        send(r.done());
    }

    std::string take_property(uint32_t win, uint32_t prop) {
        send(Req(20, 1 /* delete */).u32(win).u32(prop).u32(0).u32(0).u32(1u << 22).done());
        std::vector<uint8_t> rep;
        if (!reply(rep) || rep.size() < 32) return {};
        const uint32_t type = rd32(&rep[8]);
        if (type == atom_incr()) return {}; // too large for one transfer
        const int format = rep[1];
        const size_t n = static_cast<size_t>(rd32(&rep[16])) * static_cast<size_t>(std::max(1, format / 8));
        return std::string(reinterpret_cast<const char*>(rep.data() + 32), std::min(n, rep.size() - 32));
    }

    uint32_t atom_incr() {
        if (!a_incr_) a_incr_ = atom("INCR");
        return a_incr_;
    }

    void send_event(uint32_t dest, const uint8_t ev[32]) {
        Req r(25, 0);
        r.u32(dest).u32(0).bytes(ev, 32);
        send(r.done());
    }

    void client_message(uint32_t dest, uint32_t type, const uint32_t data[5]) {
        uint8_t ev[32] = {};
        ev[0] = 33;
        ev[1] = 32;
        auto put = [&](int off, uint32_t v) { std::memcpy(ev + off, &v, 4); };
        put(4, dest);
        put(8, type);
        for (int i = 0; i < 5; ++i) put(12 + 4 * i, data[i]);
        send_event(dest, ev);
    }

    // ------------------------------------------------------------------
    // keyboard, scale, cursors
    // ------------------------------------------------------------------

    void load_keymap() {
        const int count = max_keycode_ - min_keycode_ + 1;
        Req r(101);
        r.u8(static_cast<uint8_t>(min_keycode_)).u8(static_cast<uint8_t>(count)).u16(0);
        send(r.done());
        std::vector<uint8_t> rep;
        if (!reply(rep)) return;
        keysyms_per_code_ = rep[1];
        keymap_.assign(static_cast<size_t>(count) * keysyms_per_code_, 0);
        for (size_t i = 0; i < keymap_.size() && 32 + i * 4 + 4 <= rep.size(); ++i) keymap_[i] = rd32(&rep[32 + i * 4]);
    }

    uint32_t keysym(int keycode, int col) const {
        if (keycode < min_keycode_ || keycode > max_keycode_ || col >= keysyms_per_code_) return 0;
        return keymap_[static_cast<size_t>(keycode - min_keycode_) * keysyms_per_code_ + col];
    }

    int read_scale() {
        if (const char* s = std::getenv("FASTLOG_SCALE")) {
            const int v = std::atoi(s);
            if (v >= 50 && v <= 400) return v;
        }
        // Xft.dpi from the RESOURCE_MANAGER property (what GTK/Qt use on X11)
        send(Req(20, 0).u32(root_).u32(23 /* RESOURCE_MANAGER */).u32(31 /* STRING */).u32(0).u32(1u << 16).done());
        std::vector<uint8_t> rep;
        if (reply(rep) && rep.size() > 32) {
            const std::string res(reinterpret_cast<const char*>(rep.data() + 32), rep.size() - 32);
            const size_t p = res.find("Xft.dpi:");
            if (p != std::string::npos) {
                const double dpi = std::atof(res.c_str() + p + 8);
                if (dpi >= 48 && dpi <= 480) return static_cast<int>(dpi * 100 / 96 + 0.5);
            }
        }
        if (const char* g = std::getenv("GDK_SCALE")) {
            const int v = std::atoi(g);
            if (v >= 1 && v <= 4) return v * 100;
        }
        return 100;
    }

    void open_cursor_font() {
        cursor_font_ = new_id();
        const std::string name = "cursor";
        Req r(45);
        r.u32(cursor_font_).u16(static_cast<uint16_t>(name.size())).u16(0).bytes(name.data(), name.size());
        send(r.done());
    }

    // ------------------------------------------------------------------
    // events
    // ------------------------------------------------------------------

    static uint32_t mods_of(uint16_t state) {
        uint32_t m = 0;
        if (state & 1) m |= kModShift;
        if (state & 4) m |= kModCtrl;
        if (state & 8) m |= kModAlt;
        return m;
    }

    void handle(const Packet& p, std::vector<Event>& out) {
        const int code = p[0] & 0x7f;
        switch (code) {
            case 2: { // KeyPress
                const int kc = p[1];
                const uint16_t state = rd16(&p[28]);
                const bool shift = state & 1, caps = state & 2, level3 = state & 0x80; // Mod5 = AltGr
                const uint32_t base = keysym(kc, 0);
                Event e{Event::KeyDown};
                e.mods = mods_of(state);
                e.key = keysym_to_key(base);
                if (e.key == Key::None) e.key = keysym_to_key(keysym(kc, 1));
                if (e.key != Key::None) out.push_back(e);
                if (state & (4 | 8)) break; // Ctrl/Alt: a shortcut, not text
                int col = level3 && keysyms_per_code_ > 4 ? 4 : 0;
                uint32_t ks = keysym(kc, col);
                const bool letter = (ks >= 'a' && ks <= 'z') || (ks >= 0xe0 && ks <= 0xfe && ks != 0xf7);
                if (shift != (caps && letter)) {
                    const uint32_t up = keysym(kc, col + 1);
                    if (up) ks = up;
                    else if (letter) ks = ks >= 'a' && ks <= 'z' ? ks - 32 : ks - 32;
                }
                if (ks >= 0xff00 && ks <= 0xff1b) break; // BackSpace, Tab, Return, Escape
                if (const uint32_t cp = keysym_to_unicode(ks)) {
                    Event t{Event::Text};
                    append_utf8(t.text, cp);
                    out.push_back(t);
                }
                break;
            }
            case 4:   // ButtonPress
            case 5: { // ButtonRelease
                const int button = p[1];
                const uint32_t time = rd32(&p[4]);
                const int x = rds16(&p[24]), y = rds16(&p[26]);
                if (button >= 4 && button <= 7) {
                    if (code == 4 && button <= 5) {
                        Event e{Event::Wheel};
                        e.wheel = button == 4 ? 1.0f : -1.0f;
                        e.mods = mods_of(rd16(&p[28]));
                        e.x = x, e.y = y;
                        out.push_back(e);
                    }
                    break;
                }
                Event e{code == 4 ? Event::MouseDown : Event::MouseUp};
                e.x = x, e.y = y;
                e.button = button;
                e.mods = mods_of(rd16(&p[28]));
                if (code == 4 && button == 1) {
                    const bool dbl = time - last_click_time_ < 400 && std::abs(x - last_click_x_) < 5 &&
                                     std::abs(y - last_click_y_) < 5 && !last_was_double_;
                    e.clicks = dbl ? 2 : 1;
                    last_was_double_ = dbl;
                    last_click_time_ = time;
                    last_click_x_ = x;
                    last_click_y_ = y;
                }
                out.push_back(e);
                break;
            }
            case 6: { // MotionNotify
                Event e{Event::MouseMove};
                e.x = rds16(&p[24]), e.y = rds16(&p[26]);
                e.mods = mods_of(rd16(&p[28]));
                out.push_back(e);
                break;
            }
            case 8: { // LeaveNotify
                if (p[30] != 0) break; // only "normal" leaves, not grabs
                Event e{Event::MouseMove};
                e.x = e.y = -1;
                out.push_back(e);
                break;
            }
            case 12: // Expose
                if (rd16(&p[16]) == 0) out.push_back(Event{Event::Redraw});
                break;
            case 22: { // ConfigureNotify
                const int w = rd16(&p[20]), h = rd16(&p[22]);
                if (trace_) std::fprintf(stderr, "x11: configure %dx%d\n", w, h);
                if (w != width_ || h != height_) {
                    width_ = w;
                    height_ = h;
                    out.push_back(Event{Event::Resize});
                }
                break;
            }
            case 29: // SelectionClear
                if (rd32(&p[12]) == a_clipboard_) own_clipboard_ = false;
                break;
            case 30: answer_selection_request(p); break;
            case 31: // SelectionNotify (drag and drop data arrived)
                if (rd32(&p[12]) == a_xdnd_selection_) finish_drop(rd32(&p[20]), out);
                break;
            case 33: handle_client_message(p, out); break;
            case 34: // MappingNotify
                if (p[4] == 1) load_keymap(); // keyboard mapping changed
                break;
            default: break;
        }
    }

    void answer_selection_request(const Packet& p) {
        const uint32_t time = rd32(&p[4]), requestor = rd32(&p[12]), selection = rd32(&p[16]), target = rd32(&p[20]);
        uint32_t prop = rd32(&p[24]);
        if (!prop) prop = target; // obsolete clients
        bool ok = false;
        if (selection == a_clipboard_ && own_clipboard_) {
            if (target == a_targets_) {
                const uint32_t targets[] = {a_targets_, a_utf8_, 31 /* STRING */, a_text_, a_text_plain_utf8_};
                change_property(requestor, prop, 4 /* ATOM */, 32, targets, 5);
                ok = true;
            } else if (target == a_utf8_ || target == 31 || target == a_text_ || target == a_text_plain_utf8_) {
                change_property(requestor, prop, target == a_text_ ? a_utf8_ : target, 8, clip_.data(), clip_.size());
                ok = true;
            }
        }
        uint8_t ev[32] = {};
        ev[0] = 31; // SelectionNotify
        auto put = [&](int off, uint32_t v) { std::memcpy(ev + off, &v, 4); };
        put(4, time);
        put(8, requestor);
        put(12, selection);
        put(16, target);
        put(20, ok ? prop : 0);
        send_event(requestor, ev);
        flush();
    }

    void handle_client_message(const Packet& p, std::vector<Event>& out) {
        const uint32_t type = rd32(&p[8]);
        uint32_t l[5];
        for (int i = 0; i < 5; ++i) l[i] = rd32(&p[12 + 4 * i]);
        if (type == a_protocols_ && l[0] == a_delete_) {
            out.push_back(Event{Event::Close});
        } else if (type == a_xdnd_enter_) {
            drag_source_ = l[0];
        } else if (type == a_xdnd_position_) {
            drag_source_ = l[0];
            const uint32_t status[5] = {win_, 1 /* accept */, 0, 0, a_xdnd_copy_};
            client_message(drag_source_, a_xdnd_status_, status);
            flush();
        } else if (type == a_xdnd_drop_) {
            drag_source_ = l[0];
            // ask the source for the file list; the answer is a SelectionNotify
            send(Req(24).u32(win_).u32(a_xdnd_selection_).u32(a_uri_list_).u32(a_sel_prop_).u32(l[2]).done());
            flush();
        }
    }

    void finish_drop(uint32_t prop, std::vector<Event>& out) {
        Event e{Event::DropFiles};
        if (prop) {
            const std::string list = take_property(win_, prop);
            size_t s = 0;
            while (s < list.size()) {
                size_t nl = list.find('\n', s);
                if (nl == std::string::npos) nl = list.size();
                const std::string line = list.substr(s, nl - s);
                if (!line.empty() && line[0] != '#') {
                    const std::string path = uri_to_path(line);
                    if (!path.empty()) e.files.push_back(path);
                }
                s = nl + 1;
            }
        }
        const uint32_t fin[5] = {win_, e.files.empty() ? 0u : 1u, e.files.empty() ? 0u : a_xdnd_copy_, 0, 0};
        if (drag_source_) client_message(drag_source_, a_xdnd_finished_, fin);
        flush();
        if (!e.files.empty()) out.push_back(std::move(e));
    }

    int fd_ = -1;
    int wake_fds_[2] = {-1, -1};
    int wake_r_ = -1, wake_w_ = -1;
    bool dead_ = false, closed_ = false, local_ = false, trace_ = false;
    int display_num_ = 0, screen_num_ = 0;
    uint32_t seq_ = 0;
    std::vector<uint8_t> out_, in_;
    size_t in_pos_ = 0;
    std::deque<Packet> pending_events_;
    std::deque<std::pair<uint16_t, std::vector<uint8_t>>> replies_;
    std::deque<uint16_t> errors_;

    uint32_t id_base_ = 0, id_mask_ = 0, id_next_ = 0;
    size_t max_request_bytes_ = 262140;
    bool image_msb_ = false;
    int min_keycode_ = 8, max_keycode_ = 255;
    uint32_t root_ = 0, colormap_ = 0, visual_ = 0;
    uint8_t depth_ = 24;
    int visual_class_ = 0, pixmap_bpp_ = 0;
    int screen_w_ = 1920, screen_h_ = 1080;
    uint32_t red_mask_ = 0, green_mask_ = 0, blue_mask_ = 0;
    int rs_ = 16, gs_ = 8, bs_ = 0, rb_ = 8, gb_ = 8, bb_ = 8;
    bool fast_pixels_ = true;

    uint32_t win_ = 0, gc_ = 0, cursor_font_ = 0;
    uint32_t cursors_[4] = {};
    int width_ = 0, height_ = 0, scale_ = 100;
    std::vector<uint32_t> keymap_;
    int keysyms_per_code_ = 1;

    uint32_t last_click_time_ = 0;
    int last_click_x_ = 0, last_click_y_ = 0;
    bool last_was_double_ = false;

    std::string clip_;
    bool own_clipboard_ = false;
    uint32_t drag_source_ = 0;

    uint32_t a_protocols_ = 0, a_delete_ = 0, a_utf8_ = 0, a_net_name_ = 0, a_net_icon_name_ = 0, a_net_icon_ = 0,
             a_clipboard_ = 0, a_targets_ = 0, a_text_ = 0, a_sel_prop_ = 0, a_xdnd_aware_ = 0, a_xdnd_enter_ = 0,
             a_xdnd_position_ = 0, a_xdnd_status_ = 0, a_xdnd_drop_ = 0, a_xdnd_finished_ = 0, a_xdnd_selection_ = 0,
             a_xdnd_copy_ = 0, a_uri_list_ = 0, a_text_plain_utf8_ = 0, a_net_pid_ = 0, a_incr_ = 0;
};

} // namespace

std::unique_ptr<Window> Window::create(const std::string& title, int width, int height, std::string& error) {
    auto w = std::make_unique<X11Window>();
    if (!w->init(title, width, height, error)) return nullptr;
    return w;
}

} // namespace fastlog::gui
