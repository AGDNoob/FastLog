// Win32 window for the GUI: one top-level window that shows the software-
// rendered frame with SetDIBitsToDevice. Only user32/gdi32/shell32/comdlg-
// era APIs that exist on every Windows since 7; newer ones (per-monitor DPI,
// dark title bar) are looked up at run time and skipped where missing.

#include "gui/window.hpp"

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <deque>
#include <mutex>

namespace fastlog::gui {

namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const wchar_t* w, int len = -1) {
    if (!w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, len, s.data(), n, nullptr, nullptr);
    if (len < 0 && !s.empty()) s.pop_back(); // terminator
    return s;
}

uint32_t current_mods() {
    uint32_t m = 0;
    if (GetKeyState(VK_SHIFT) & 0x8000) m |= kModShift;
    if (GetKeyState(VK_CONTROL) & 0x8000) m |= kModCtrl;
    if (GetKeyState(VK_MENU) & 0x8000) m |= kModAlt;
    return m;
}

Key map_vk(WPARAM vk) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return static_cast<Key>(vk);
    if (vk >= VK_F1 && vk <= VK_F12) return static_cast<Key>(static_cast<uint32_t>(Key::F1) + (vk - VK_F1));
    switch (vk) {
        case VK_BACK: return Key::Backspace;
        case VK_TAB: return Key::Tab;
        case VK_RETURN: return Key::Enter;
        case VK_ESCAPE: return Key::Escape;
        case VK_SPACE: return Key::Space;
        case VK_LEFT: return Key::Left;
        case VK_RIGHT: return Key::Right;
        case VK_UP: return Key::Up;
        case VK_DOWN: return Key::Down;
        case VK_PRIOR: return Key::PageUp;
        case VK_NEXT: return Key::PageDown;
        case VK_HOME: return Key::Home;
        case VK_END: return Key::End;
        case VK_DELETE: return Key::Delete;
        case VK_INSERT: return Key::Insert;
        default: return Key::None;
    }
}

constexpr UINT kWakeMsg = WM_APP + 1;
const wchar_t kClassName[] = L"FastLogWindow";

class Win32Window final : public Window {
public:
    ~Win32Window() override {
        if (icon_big_) DestroyIcon(icon_big_);
        if (icon_small_) DestroyIcon(icon_small_);
        if (hwnd_) DestroyWindow(hwnd_);
        if (com_) CoUninitialize();
    }

    bool init(const std::string& title, int width, int height, std::string& error) {
        enable_dpi_awareness();
        com_ = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE));
        HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = &Win32Window::proc;
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1)); // from the .rc, if linked in
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kClassName;
        RegisterClassExW(&wc); // fails harmlessly if already registered

        // initial size in physical pixels for the primary monitor's DPI
        const int scale = system_scale();
        const int w = width * scale / 100, h = height * scale / 100;
        RECT wr{0, 0, w, h};
        AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int ww = std::min<int>(wr.right - wr.left, work.right - work.left);
        const int wh = std::min<int>(wr.bottom - wr.top, work.bottom - work.top);
        hwnd_ = CreateWindowExW(WS_EX_ACCEPTFILES, kClassName, widen(title).c_str(), WS_OVERLAPPEDWINDOW,
                                work.left + (work.right - work.left - ww) / 2, work.top + (work.bottom - work.top - wh) / 2,
                                ww, wh, nullptr, nullptr, inst, this);
        if (!hwnd_) {
            error = "CreateWindowEx failed (" + std::to_string(GetLastError()) + ")";
            return false;
        }
        dark_title_bar();
        ShowWindow(hwnd_, SW_SHOWNORMAL);
        UpdateWindow(hwnd_);
        return true;
    }

    bool wait(std::vector<Event>& out, int timeout_ms) override {
        if (closed_) return false;
        if (timeout_ms != 0 && queue_.empty()) {
            MsgWaitForMultipleObjectsEx(0, nullptr, timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms), QS_ALLINPUT,
                                        MWMO_INPUTAVAILABLE);
        }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) closed_ = true;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        for (auto& e : queue_) out.push_back(std::move(e));
        queue_.clear();
        if (closed_) out.push_back(Event{Event::Close});
        return true;
    }

    void present(const uint32_t* px, int w, int h) override {
        last_.assign(px, px + static_cast<size_t>(w) * h);
        last_w_ = w;
        last_h_ = h;
        HDC dc = GetDC(hwnd_);
        blit(dc);
        ReleaseDC(hwnd_, dc);
    }

    void client_size(int& w, int& h) override {
        RECT r{};
        GetClientRect(hwnd_, &r);
        w = r.right - r.left;
        h = r.bottom - r.top;
    }

    int scale_percent() override {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        static auto fn = reinterpret_cast<GetDpiForWindowFn>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow")));
        if (fn) return static_cast<int>(fn(hwnd_) * 100 / 96);
        return system_scale();
    }

    void set_title(const std::string& utf8) override { SetWindowTextW(hwnd_, widen(utf8).c_str()); }

    void set_cursor(Cursor c) override {
        LPCWSTR id = IDC_ARROW;
        switch (c) {
            case Cursor::IBeam: id = IDC_IBEAM; break;
            case Cursor::Hand: id = IDC_HAND; break;
            case Cursor::ResizeV: id = IDC_SIZENS; break;
            default: break;
        }
        cursor_ = LoadCursorW(nullptr, id);
        POINT p;
        GetCursorPos(&p);
        ScreenToClient(hwnd_, &p);
        RECT r;
        GetClientRect(hwnd_, &r);
        if (PtInRect(&r, p)) SetCursor(cursor_);
    }

    void set_icon(const std::vector<uint32_t>& px, int size) override {
        if (HICON big = make_icon(px, size)) {
            SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(big));
            if (icon_big_) DestroyIcon(icon_big_);
            icon_big_ = big;
        }
        if (HICON small = make_icon(px, size)) {
            SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(small));
            if (icon_small_) DestroyIcon(icon_small_);
            icon_small_ = small;
        }
    }

    void set_clipboard(const std::string& utf8) override {
        if (!OpenClipboard(hwnd_)) return;
        EmptyClipboard();
        const std::wstring w = widen(utf8);
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (w.size() + 1) * sizeof(wchar_t));
        if (mem) {
            void* p = GlobalLock(mem);
            memcpy(p, w.c_str(), (w.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
        }
        CloseClipboard();
    }

    std::string clipboard() override {
        std::string out;
        if (!OpenClipboard(hwnd_)) return out;
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
            if (auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
                out = narrow(p);
                GlobalUnlock(h);
            }
        }
        CloseClipboard();
        return out;
    }

    bool has_native_dialogs() override { return com_; }

    std::string open_dialog(bool folder) override {
        std::string result;
        IFileOpenDialog* dlg = nullptr;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                                    reinterpret_cast<void**>(&dlg)))) {
            return result;
        }
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST));
        if (!folder) {
            const COMDLG_FILTERSPEC types[] = {
                {L"Log and text files", L"*.log;*.txt;*.out;*.err;*.json;*.csv;*.trace;*.log.*"},
                {L"All files", L"*.*"},
            };
            dlg->SetFileTypes(2, types);
        }
        dlg->SetTitle(folder ? L"Open folder" : L"Open log file");
        if (SUCCEEDED(dlg->Show(hwnd_))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item))) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                    result = narrow(path);
                    CoTaskMemFree(path);
                }
                item->Release();
            }
        }
        dlg->Release();
        return result;
    }

    void wake() override { PostMessageW(hwnd_, kWakeMsg, 0, 0); }

private:
    static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        Win32Window* self = nullptr;
        if (msg == WM_NCCREATE) {
            self = static_cast<Win32Window*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
            enable_nc_scaling(hwnd);
        } else {
            self = reinterpret_cast<Win32Window*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (self) return self->handle(msg, wp, lp);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void push(Event e) { queue_.push_back(std::move(e)); }

    Event mouse_event(Event::Type t, LPARAM lp) {
        Event e{t};
        e.x = GET_X_LPARAM(lp);
        e.y = GET_Y_LPARAM(lp);
        e.mods = current_mods();
        return e;
    }

    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_CLOSE:
                closed_ = true;
                return 0;
            case WM_ERASEBKGND: return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC dc = BeginPaint(hwnd_, &ps);
                blit(dc);
                EndPaint(hwnd_, &ps);
                return 0;
            }
            case WM_ENTERSIZEMOVE: in_size_move_ = true; break;
            case WM_EXITSIZEMOVE: in_size_move_ = false; break;
            case WM_SIZE:
                push(Event{Event::Resize});
                // The system's move/size loop runs instead of ours: draw here.
                if (in_size_move_ && on_live_resize) on_live_resize();
                return 0;
            case WM_DPICHANGED: {
                const RECT* r = reinterpret_cast<const RECT*>(lp);
                SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                push(Event{Event::Redraw});
                return 0;
            }
            case WM_GETMINMAXINFO: {
                auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
                mm->ptMinTrackSize.x = 640 * system_scale() / 100;
                mm->ptMinTrackSize.y = 420 * system_scale() / 100;
                return 0;
            }
            case WM_SETCURSOR:
                if (LOWORD(lp) == HTCLIENT) {
                    SetCursor(cursor_ ? cursor_ : LoadCursorW(nullptr, IDC_ARROW));
                    return TRUE;
                }
                break;
            case WM_MOUSEMOVE:
                if (!tracking_) {
                    TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd_, 0};
                    TrackMouseEvent(&t);
                    tracking_ = true;
                }
                push(mouse_event(Event::MouseMove, lp));
                return 0;
            case WM_MOUSELEAVE: {
                tracking_ = false;
                Event e{Event::MouseMove};
                e.x = e.y = -1;
                push(e);
                return 0;
            }
            case WM_LBUTTONDOWN:
            case WM_LBUTTONDBLCLK:
            case WM_RBUTTONDOWN:
            case WM_MBUTTONDOWN: {
                Event e = mouse_event(Event::MouseDown, lp);
                e.button = msg == WM_RBUTTONDOWN ? 3 : msg == WM_MBUTTONDOWN ? 2 : 1;
                e.clicks = msg == WM_LBUTTONDBLCLK ? 2 : 1;
                push(e);
                SetCapture(hwnd_);
                return 0;
            }
            case WM_LBUTTONUP:
            case WM_RBUTTONUP:
            case WM_MBUTTONUP: {
                Event e = mouse_event(Event::MouseUp, lp);
                e.button = msg == WM_RBUTTONUP ? 3 : msg == WM_MBUTTONUP ? 2 : 1;
                push(e);
                ReleaseCapture();
                return 0;
            }
            case WM_MOUSEWHEEL: {
                Event e{Event::Wheel};
                e.wheel = GET_WHEEL_DELTA_WPARAM(wp) / static_cast<float>(WHEEL_DELTA);
                e.mods = current_mods();
                push(e);
                return 0;
            }
            case WM_KEYDOWN:
            case WM_SYSKEYDOWN: {
                const Key k = map_vk(wp);
                if (k != Key::None) {
                    Event e{Event::KeyDown};
                    e.key = k;
                    e.mods = current_mods();
                    push(e);
                }
                if (msg == WM_SYSKEYDOWN && wp != VK_F4) return 0; // keep Alt from opening the system menu
                break;
            }
            case WM_CHAR: {
                const wchar_t ch = static_cast<wchar_t>(wp);
                if (ch >= 0xD800 && ch <= 0xDBFF) {
                    high_surrogate_ = ch;
                    return 0;
                }
                if (ch < 0x20 || ch == 0x7F) return 0; // control keys come as WM_KEYDOWN
                wchar_t buf[3] = {0, 0, 0};
                if (ch >= 0xDC00 && ch <= 0xDFFF) {
                    if (!high_surrogate_) return 0;
                    buf[0] = high_surrogate_;
                    buf[1] = ch;
                } else {
                    buf[0] = ch;
                }
                high_surrogate_ = 0;
                Event e{Event::Text};
                e.text = narrow(buf);
                push(e);
                return 0;
            }
            case WM_DROPFILES: {
                HDROP drop = reinterpret_cast<HDROP>(wp);
                Event e{Event::DropFiles};
                const UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
                for (UINT i = 0; i < n; ++i) {
                    const UINT len = DragQueryFileW(drop, i, nullptr, 0);
                    std::wstring w(len + 1, L'\0');
                    DragQueryFileW(drop, i, w.data(), len + 1);
                    w.resize(len);
                    e.files.push_back(narrow(w.c_str(), static_cast<int>(w.size())));
                }
                DragFinish(drop);
                SetForegroundWindow(hwnd_);
                push(e);
                return 0;
            }
            case kWakeMsg: push(Event{Event::Redraw}); return 0;
            default: break;
        }
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }

    void blit(HDC dc) {
        if (last_.empty()) {
            RECT r;
            GetClientRect(hwnd_, &r);
            HBRUSH b = CreateSolidBrush(RGB(0x0E, 0x10, 0x14));
            FillRect(dc, &r, b);
            DeleteObject(b);
            return;
        }
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = last_w_;
        bi.bmiHeader.biHeight = -last_h_; // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        SetDIBitsToDevice(dc, 0, 0, static_cast<DWORD>(last_w_), static_cast<DWORD>(last_h_), 0, 0, 0,
                          static_cast<UINT>(last_h_), last_.data(), &bi, DIB_RGB_COLORS);
    }

    HICON make_icon(const std::vector<uint32_t>& px, int size) {
        BITMAPV5HEADER bh = {};
        bh.bV5Size = sizeof(bh);
        bh.bV5Width = size;
        bh.bV5Height = -size;
        bh.bV5Planes = 1;
        bh.bV5BitCount = 32;
        bh.bV5Compression = BI_BITFIELDS;
        bh.bV5RedMask = 0x00FF0000;
        bh.bV5GreenMask = 0x0000FF00;
        bh.bV5BlueMask = 0x000000FF;
        bh.bV5AlphaMask = 0xFF000000;
        void* bits = nullptr;
        HDC dc = GetDC(nullptr);
        HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bh), DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, dc);
        if (!color) return nullptr;
        memcpy(bits, px.data(), px.size() * 4);
        HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
        ICONINFO ii = {};
        ii.fIcon = TRUE;
        ii.hbmColor = color;
        ii.hbmMask = mask;
        HICON icon = CreateIconIndirect(&ii);
        DeleteObject(color);
        DeleteObject(mask);
        return icon;
    }

    static int system_scale() {
        HDC dc = GetDC(nullptr);
        const int dpi = GetDeviceCaps(dc, LOGPIXELSX);
        ReleaseDC(nullptr, dc);
        return dpi > 0 ? dpi * 100 / 96 : 100;
    }

    static void enable_dpi_awareness() {
        HMODULE user = GetModuleHandleW(L"user32.dll");
        using SetCtx = BOOL(WINAPI*)(HANDLE);
        if (auto fn = reinterpret_cast<SetCtx>(reinterpret_cast<void*>(GetProcAddress(user, "SetProcessDpiAwarenessContext")))) {
            if (fn(reinterpret_cast<HANDLE>(-4))) return; // PER_MONITOR_AWARE_V2 (Windows 10 1703+)
        }
        using SetAware = BOOL(WINAPI*)();
        if (auto fn = reinterpret_cast<SetAware>(reinterpret_cast<void*>(GetProcAddress(user, "SetProcessDPIAware")))) fn();
    }

    static void enable_nc_scaling(HWND hwnd) {
        using Fn = BOOL(WINAPI*)(HWND);
        if (auto fn = reinterpret_cast<Fn>(
                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "EnableNonClientDpiScaling")))) {
            fn(hwnd);
        }
    }

    void dark_title_bar() {
        HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
        if (!dwm) return;
        using Fn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
        if (auto fn = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(dwm, "DwmSetWindowAttribute")))) {
            const BOOL on = TRUE;
            if (FAILED(fn(hwnd_, 20, &on, sizeof(on)))) fn(hwnd_, 19, &on, sizeof(on)); // DWMWA_USE_IMMERSIVE_DARK_MODE
            const COLORREF caption = RGB(0x15, 0x18, 0x20);
            fn(hwnd_, 35, &caption, sizeof(caption)); // DWMWA_CAPTION_COLOR (Windows 11)
        }
    }

    HWND hwnd_ = nullptr;
    bool com_ = false;
    bool closed_ = false;
    bool tracking_ = false;
    bool in_size_move_ = false;
    wchar_t high_surrogate_ = 0;
    HCURSOR cursor_ = nullptr;
    HICON icon_big_ = nullptr, icon_small_ = nullptr;
    std::deque<Event> queue_;
    std::vector<uint32_t> last_;
    int last_w_ = 0, last_h_ = 0;
};

} // namespace

std::unique_ptr<Window> Window::create(const std::string& title, int width, int height, std::string& error) {
    auto w = std::make_unique<Win32Window>();
    if (!w->init(title, width, height, error)) return nullptr;
    return w;
}

} // namespace fastlog::gui
