// FastLog GUI entry point (fastlog-gui / FastLog.exe).
//
//   fastlog-gui [files or folders...]
//
// Developer options (no window needed -- used by the tests and for the
// screenshots in the README):
//   --screenshot out.png  render one frame offscreen and save it
//   --size WxH            canvas size for --screenshot (default 1440x900)
//   --scale N             display scale in percent (default 100)
//   --search TEXT         --filter 0|1|2   --select ROW   --browser DIR
//   --write-icon out.ico  write the application icon (.ico, or a 256 px .png)
//   --threads N

#include "app.hpp"
#include "../io/source.hpp"
#include "canvas.hpp"
#include "window.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#endif

using namespace fastlog::gui;

namespace {

void show_error(const std::string& msg) {
#ifdef _WIN32
    std::wstring w(msg.size() + 1, L'\0');
    const int n = MultiByteToWideChar(CP_UTF8, 0, msg.c_str(), -1, w.data(), static_cast<int>(w.size()));
    w.resize(n > 0 ? static_cast<size_t>(n - 1) : 0);
    MessageBoxW(nullptr, w.c_str(), L"FastLog", MB_OK | MB_ICONERROR);
#else
    std::fprintf(stderr, "fastlog-gui: %s\n", msg.c_str());
#endif
}

// The app icon at `size` px, with alpha: the logo is drawn once on black and
// once on white; the difference gives the coverage of every pixel.
std::vector<uint32_t> render_icon(int size) {
    Canvas black, white;
    black.resize(size, size);
    white.resize(size, size);
    black.clear(rgb(0x000000));
    white.clear(rgb(0xFFFFFF));
    const int pad = std::max(0, size / 32);
    icons::logo(black, {pad, pad, size - 2 * pad, size - 2 * pad});
    icons::logo(white, {pad, pad, size - 2 * pad, size - 2 * pad});
    std::vector<uint32_t> out(static_cast<size_t>(size) * size);
    for (size_t i = 0; i < out.size(); ++i) {
        const uint32_t b = black.pixels()[i], w = white.pixels()[i];
        // per channel: w - b = 255 * (1 - a)
        const int a = 255 - (static_cast<int>((w >> 8) & 0xFF) - static_cast<int>((b >> 8) & 0xFF));
        if (a <= 0) {
            out[i] = 0;
            continue;
        }
        auto ch = [&](int shift) {
            const int v = static_cast<int>((b >> shift) & 0xFF) * 255 / a; // un-premultiply
            return static_cast<uint32_t>(std::min(255, v)) << shift;
        };
        out[i] = static_cast<uint32_t>(a) << 24 | ch(16) | ch(8) | ch(0);
    }
    return out;
}

bool parse_int(const char* s, int& out) {
    if (!s || !*s) return false;
    long v = 0;
    for (const char* p = s; *p; ++p) {
        if (*p < '0' || *p > '9' || v > 1000000) return false;
        v = v * 10 + (*p - '0');
    }
    out = static_cast<int>(v);
    return true;
}

struct Args {
    std::vector<std::string> paths;
    std::string screenshot, write_icon, search, browser, remote, since, until;
    int width = 1440, height = 900, scale = 100, filter = -1, threads = 0;
    long long select = -1;
    bool regex = false, bookmark = false, export_lines = false;
};

bool parse_args(const std::vector<std::string>& argv, Args& a, std::string& err) {
    for (size_t i = 1; i < argv.size(); ++i) {
        const std::string& s = argv[i];
        auto value = [&](const char* name) -> const char* {
            if (i + 1 >= argv.size()) {
                err = std::string(name) + " needs a value";
                return nullptr;
            }
            return argv[++i].c_str();
        };
        if (s == "--screenshot") {
            const char* v = value("--screenshot");
            if (!v) return false;
            a.screenshot = v;
        } else if (s == "--write-icon") {
            const char* v = value("--write-icon");
            if (!v) return false;
            a.write_icon = v;
        } else if (s == "--size") {
            const char* v = value("--size");
            if (!v) return false;
            const char* x = std::strchr(v, 'x');
            if (!x) {
                err = "--size wants WxH";
                return false;
            }
            const std::string w(v, x);
            if (!parse_int(w.c_str(), a.width) || !parse_int(x + 1, a.height) || a.width < 200 || a.height < 150 ||
                a.width > 8000 || a.height > 8000) {
                err = "bad --size";
                return false;
            }
        } else if (s == "--scale") {
            const char* v = value("--scale");
            if (!v || !parse_int(v, a.scale) || a.scale < 50 || a.scale > 400) {
                err = "bad --scale";
                return false;
            }
        } else if (s == "--search") {
            const char* v = value("--search");
            if (!v) return false;
            a.search = v;
        } else if (s == "--regex") {
            a.regex = true;
        } else if (s == "--export") {
            a.export_lines = true; // save the shown lines, print where
        } else if (s == "--bookmark") {
            a.bookmark = true; // bookmark the --select row
        } else if (s == "--filter") {
            const char* v = value("--filter");
            if (!v || !parse_int(v, a.filter) || a.filter > 2) {
                err = "bad --filter";
                return false;
            }
        } else if (s == "--select") {
            int n = 0;
            const char* v = value("--select");
            if (!v || !parse_int(v, n)) {
                err = "bad --select";
                return false;
            }
            a.select = n;
        } else if (s == "--since" || s == "--until") {
            const char* v = value(s.c_str());
            if (!v) return false;
            (s == "--since" ? a.since : a.until) = v; // screenshots: a time range as if dragged in the timeline
        } else if (s == "--remote-dialog") {
            const char* v = value("--remote-dialog");
            if (!v) return false;
            a.remote = v; // screenshots: show the "Open from a server" dialog
        } else if (s == "--browser") {
            const char* v = value("--browser");
            if (!v) return false;
            a.browser = v;
        } else if (s == "--threads" || s == "-j") {
            const char* v = value("--threads");
            if (!v || !parse_int(v, a.threads) || a.threads > 256) {
                err = "bad --threads";
                return false;
            }
        } else if (s == "--") {
            for (++i; i < argv.size(); ++i) a.paths.push_back(argv[i]);
        } else if (s.size() > 1 && s[0] == '-' && s[1] == '-') {
            err = "unknown option " + s;
            return false;
        } else {
            a.paths.push_back(s);
        }
    }
    return true;
}

int run_screenshot(const Args& a) {
    App app(static_cast<unsigned>(a.threads));
    Canvas canvas;
    canvas.resize(a.width, a.height);
    Input in;
    if (!a.paths.empty()) {
        app.open(a.paths);
        app.wait_idle();
        if (a.filter >= 0) app.set_level_filter(a.filter);
        if (a.regex) app.set_regex(true);
        if (!a.search.empty()) app.set_search(a.search);
        if (!a.since.empty() || !a.until.empty()) {
            const int64_t now = fastlog::inspect::local_now_ms();
            app.set_time_range(fastlog::inspect::parse_user_time(a.since, now, false),
                               fastlog::inspect::parse_user_time(a.until, now, true));
        }
        app.wait_idle();
    }
    // first frame lays out (rows per page etc.), the second uses it
    app.frame(canvas, in, a.scale);
    if (a.select >= 0) app.select_row(a.select);
    if (a.select >= 0 && a.bookmark) app.bookmark_selected();
    if (a.export_lines) std::printf("%s\n", app.export_shown().c_str());
    if (!a.browser.empty()) app.show_browser(a.browser);
    if (!a.remote.empty()) app.show_remote_dialog(a.remote == "-" ? "" : a.remote);
    app.frame(canvas, in, a.scale);
    app.frame(canvas, in, a.scale);
    if (!canvas.save_png(a.screenshot)) {
        std::fprintf(stderr, "cannot write %s\n", a.screenshot.c_str());
        return 2;
    }
    return 0;
}

int run_window(const Args& a) {
    std::string err;
    auto win = Window::create("FastLog", 1360, 860, err);
    if (!win) {
        show_error("Cannot open a window: " + err + "\n\nThe command line version (fastlog) works without one.");
        return 2;
    }
    win->set_icon(render_icon(64), 64);
    App app(static_cast<unsigned>(a.threads));
    app.attach(win.get());
    if (!a.paths.empty()) app.open(a.paths);

    Canvas canvas;
    Input in;
    std::vector<Event> events;
    bool redraw = true;
    Cursor last_cursor = Cursor::Arrow;
    // Draws one frame; false if there is nothing to draw on (minimized).
    auto render = [&]() {
        int w = 0, h = 0;
        win->client_size(w, h);
        if (w <= 0 || h <= 0) return false;
        if (canvas.width() != w || canvas.height() != h) canvas.resize(w, h);
        redraw = app.frame(canvas, in, win->scale_percent());
        win->present(canvas.pixels(), w, h);
        if (app.cursor() != last_cursor) {
            last_cursor = app.cursor();
            win->set_cursor(last_cursor);
        }
        return true;
    };
    win->on_live_resize = [&] {
        Input saved = in;
        in = Input();
        in.mx = saved.mx;
        in.my = saved.my;
        render();
        in = saved;
    };
    for (;;) {
        events.clear();
        const int timeout = redraw ? 0 : app.tick_ms();
        if (!win->wait(events, timeout)) break;
        bool closed = false;
        // input for this frame
        in.pressed = in.released = in.right_pressed = false;
        in.wheel = 0;
        in.keys.clear();
        in.text.clear();
        in.text_consumed = false;
        std::vector<std::string> dropped;
        for (Event& e : events) {
            switch (e.type) {
                case Event::MouseMove:
                    in.mx = e.x;
                    in.my = e.y;
                    break;
                case Event::MouseDown:
                    in.mx = e.x;
                    in.my = e.y;
                    if (e.button == 1) {
                        in.pressed = in.down = true;
                        in.clicks = e.clicks;
                    } else if (e.button == 3) {
                        in.right_pressed = true;
                    }
                    break;
                case Event::MouseUp:
                    in.mx = e.x;
                    in.my = e.y;
                    if (e.button == 1) {
                        in.released = true;
                        in.down = false;
                    }
                    break;
                case Event::Wheel: in.wheel += e.wheel; break;
                case Event::KeyDown: in.keys.push_back({e.key, e.mods}); break;
                case Event::Text: in.text += e.text; break;
                case Event::DropFiles: dropped = e.files; break;
                case Event::Close: closed = true; break;
                default: break;
            }
            in.mods = e.mods ? e.mods : in.mods;
        }
        if (closed) break;
        if (!dropped.empty()) app.open(dropped);

        if (!render()) redraw = false; // minimized
        // a click that both pressed and released in one batch has been
        // handled; nothing stays "down"
        if (in.released) in.down = false;
    }
    return 0;
}

int run(const std::vector<std::string>& argv) {
    Args a;
    std::string err;
    if (!parse_args(argv, a, err)) {
        show_error(err);
        return 2;
    }
    if (!a.write_icon.empty() && a.write_icon.size() > 4 && a.write_icon.substr(a.write_icon.size() - 4) == ".png") {
        const auto png = encode_png(render_icon(256).data(), 256, 256, true); // Linux desktop icon
        std::ofstream f(a.write_icon, std::ios::binary);
        f.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
        return f ? 0 : 2;
    }
    if (!a.write_icon.empty()) {
        std::vector<std::pair<int, std::vector<uint32_t>>> imgs;
        for (int s : {16, 20, 24, 32, 40, 48, 64, 256}) imgs.push_back({s, render_icon(s)});
        const auto ico = encode_ico(imgs);
        std::ofstream f(a.write_icon, std::ios::binary);
        f.write(reinterpret_cast<const char*>(ico.data()), static_cast<std::streamsize>(ico.size()));
        return f ? 0 : 2;
    }
    if (!a.screenshot.empty()) return run_screenshot(a);
    return run_window(a);
}

} // namespace

#ifdef _WIN32
// GUI subsystem: no console. Arguments come as UTF-16 from the shell.
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(n > 0 ? static_cast<size_t>(n - 1) : 0, '\0');
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        args.push_back(std::move(s));
    }
    LocalFree(wargv);
    // Started by ssh to answer a password prompt (see io/source.hpp): before
    // anything touches standard output.
    if (fastlog::io::askpass_requested()) return fastlog::io::askpass_main(std::vector<std::string>(args.begin() + 1, args.end()), false);
    // Started from a console with --screenshot etc.: let printf reach it.
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        std::freopen("CONOUT$", "w", stdout);
        std::freopen("CONOUT$", "w", stderr);
    }
    return run(args);
}
#else
int main(int argc, char** argv) {
    if (fastlog::io::askpass_requested()) return fastlog::io::askpass_main(std::vector<std::string>(argv + 1, argv + argc), false);
    return run(std::vector<std::string>(argv, argv + argc));
}
#endif
