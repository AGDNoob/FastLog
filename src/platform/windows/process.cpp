// Windows: starting other programs (curl, sftp), standard input, the
// console (password prompts, Ctrl+C).

#include "../platform.hpp"

#ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <thread>

namespace fastlog::platform {

std::string wide_to_utf8(const wchar_t* w, size_t n); // system.cpp

namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string message(DWORD e) {
    char buf[256];
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, buf,
                             sizeof(buf), nullptr);
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ' || buf[n - 1] == '.')) --n;
    return n ? std::string(buf, n) : "error " + std::to_string(e);
}

// One argument, quoted so that the C runtime of the program splits the
// command line back into exactly this argument.
void append_arg(std::wstring& cmd, const std::wstring& a) {
    if (!cmd.empty()) cmd += L' ';
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        cmd += a;
        return;
    }
    cmd += L'"';
    size_t backslashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') {
            cmd.append(backslashes * 2 + 1, L'\\');
        } else {
            cmd.append(backslashes, L'\\');
        }
        cmd += c;
        backslashes = 0;
    }
    cmd.append(backslashes * 2, L'\\');
    cmd += L'"';
}

bool same_name(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(), static_cast<int>(b.size()), TRUE) ==
           CSTR_EQUAL;
}

// Our environment plus `extra`, as the sorted block CreateProcessW wants.
std::vector<wchar_t> environment_block(const std::vector<std::pair<std::string, std::string>>& extra) {
    std::vector<std::wstring> vars;
    if (wchar_t* env = GetEnvironmentStringsW()) {
        for (const wchar_t* p = env; *p; p += std::wcslen(p) + 1) vars.emplace_back(p);
        FreeEnvironmentStringsW(env);
    }
    auto name_of = [](const std::wstring& v) { return v.substr(0, v.find(L'=', 1)); }; // "=C:=..." entries
    for (const auto& [k, v] : extra) {
        const std::wstring name = widen(k);
        vars.erase(std::remove_if(vars.begin(), vars.end(), [&](const std::wstring& x) { return same_name(name_of(x), name); }),
                   vars.end());
        vars.push_back(name + L"=" + widen(v));
    }
    std::sort(vars.begin(), vars.end(), [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    std::vector<wchar_t> block;
    for (const auto& v : vars) {
        block.insert(block.end(), v.begin(), v.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

bool is_file(const std::filesystem::path& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

std::atomic<bool> g_interrupted{false};

BOOL WINAPI on_console_event(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        g_interrupted = true;
        return TRUE;
    }
    return FALSE;
}

} // namespace

int run_process(const ProcessSpec& spec, const std::function<bool(const char*, size_t)>& on_output,
                std::string& errors, const std::atomic<bool>* cancel) {
    errors.clear();
    if (spec.args.empty()) {
        errors = "no program given";
        return -1;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
    if (!CreatePipe(&in_r, &in_w, &sa, 64 * 1024) || !CreatePipe(&out_r, &out_w, &sa, 64 * 1024) ||
        !CreatePipe(&err_r, &err_w, &sa, 0)) {
        errors = "can't create a pipe: " + message(GetLastError());
        for (HANDLE h : {in_r, in_w, out_r, out_w, err_r, err_w}) {
            if (h) CloseHandle(h);
        }
        return -1;
    }
    for (HANDLE h : {in_w, out_r, err_r}) SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);

    // The program inherits exactly these three handles, not the pipes of
    // other programs that other threads start at the same time.
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attr_buf(attr_size);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size);
    HANDLE inherit[3] = {in_r, out_w, err_w};
    UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in_r;
    si.StartupInfo.hStdOutput = out_w;
    si.StartupInfo.hStdError = err_w;
    si.lpAttributeList = attrs;

    std::wstring cmd;
    for (const std::string& a : spec.args) append_arg(cmd, widen(a));
    std::vector<wchar_t> env = environment_block(spec.env);
    DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT;
    // From the window program: no console window. From the command line
    // the program shares the console (ssh asks for passwords there).
    if (!GetConsoleWindow()) flags |= CREATE_NO_WINDOW;
    PROCESS_INFORMATION pi{};
    const std::wstring app = widen(spec.args[0]);
    const BOOL ok = CreateProcessW(app.c_str(), cmd.data(), nullptr, nullptr, TRUE, flags, env.data(), nullptr,
                                   &si.StartupInfo, &pi);
    const DWORD start_error = GetLastError();
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(in_r);
    CloseHandle(out_w);
    CloseHandle(err_w);
    if (!ok) {
        CloseHandle(in_w);
        CloseHandle(out_r);
        CloseHandle(err_r);
        errors = "can't start " + spec.args[0] + ": " + message(start_error);
        return -1;
    }
    CloseHandle(pi.hThread);

    for (size_t done = 0; done < spec.input.size();) {
        DWORD n = 0;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(spec.input.size() - done, 1u << 20));
        if (!WriteFile(in_w, spec.input.data() + done, want, &n, nullptr) || n == 0) break;
        done += n;
    }
    CloseHandle(in_w);

    std::atomic<bool> stop{false};
    std::string err_text;
    std::thread err_reader([&] {
        char b[4096];
        DWORD n = 0;
        while (ReadFile(err_r, b, sizeof(b), &n, nullptr) && n) {
            err_text.append(b, n);
            if (err_text.size() > 65536) err_text.erase(0, err_text.size() - 65536);
        }
    });
    std::thread watcher([&] {
        while (WaitForSingleObject(pi.hProcess, 100) == WAIT_TIMEOUT) {
            if (stop || (cancel && cancel->load()) || interrupted()) {
                stop = true;
                TerminateProcess(pi.hProcess, 1);
                break;
            }
        }
    });
    std::vector<char> buf(64 * 1024);
    DWORD n = 0;
    while (ReadFile(out_r, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) && n) {
        if (!stop && !on_output(buf.data(), n)) stop = true; // read on until it has ended
    }
    watcher.join();
    err_reader.join();
    CloseHandle(out_r);
    CloseHandle(err_r);
    DWORD code = 1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    errors = std::move(err_text);
    return stop ? -1 : static_cast<int>(code);
}

std::filesystem::path find_program(const std::string& name) {
    std::wstring file = widen(name);
    if (file.find(L'.') == std::wstring::npos) file += L".exe";
    std::vector<std::filesystem::path> dirs;
    wchar_t sys[MAX_PATH + 1];
    const UINT n = GetSystemDirectoryW(sys, MAX_PATH + 1);
    if (n && n <= MAX_PATH) {
        dirs.emplace_back(std::wstring(sys, n));
        dirs.push_back(dirs.back() / L"OpenSSH");
    }
    const DWORD len = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    if (len) {
        std::wstring path(len, L'\0');
        path.resize(GetEnvironmentVariableW(L"PATH", path.data(), len));
        size_t a = 0;
        while (a <= path.size()) {
            size_t b = path.find(L';', a);
            if (b == std::wstring::npos) b = path.size();
            std::wstring dir = path.substr(a, b - a);
            dir.erase(std::remove(dir.begin(), dir.end(), L'"'), dir.end());
            // Only absolute folders: never the current one.
            if (!dir.empty() && std::filesystem::path(dir).is_absolute()) dirs.emplace_back(dir);
            a = b + 1;
        }
    }
    for (const auto& d : dirs) {
        const auto p = d / file;
        if (is_file(p)) return p;
    }
    return {};
}

std::filesystem::path self_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) {
            buf.resize(n);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

bool stdin_is_terminal() {
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) return true; // nothing to read
    const DWORD type = GetFileType(h);
    return type == FILE_TYPE_CHAR || type == FILE_TYPE_UNKNOWN;
}

bool stderr_is_terminal() {
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode = 0;
    return h && h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode);
}

size_t read_stdin(char* buf, size_t n) {
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) return 0;
    DWORD got = 0;
    const DWORD want = static_cast<DWORD>(std::min<size_t>(n, 1u << 30));
    if (!ReadFile(h, buf, want, &got, nullptr)) return 0; // ERROR_BROKEN_PIPE: the writer is done
    return got;
}

bool read_password(const std::string& prompt, std::string& password) {
    password.clear();
    HANDLE in = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, 0, nullptr);
    if (in == INVALID_HANDLE_VALUE) return false;
    HANDLE out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, 0, nullptr);
    DWORD mode = 0;
    if (!GetConsoleMode(in, &mode)) {
        CloseHandle(in);
        if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
        return false;
    }
    SetConsoleMode(in, (mode | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT) & ~ENABLE_ECHO_INPUT);
    DWORD n = 0;
    if (out != INVALID_HANDLE_VALUE) {
        const std::wstring p = widen(prompt);
        WriteConsoleW(out, p.c_str(), static_cast<DWORD>(p.size()), &n, nullptr);
    }
    wchar_t buf[1024];
    DWORD got = 0;
    const BOOL ok = ReadConsoleW(in, buf, 1023, &got, nullptr);
    SetConsoleMode(in, mode);
    if (out != INVALID_HANDLE_VALUE) {
        WriteConsoleW(out, L"\r\n", 2, &n, nullptr);
        CloseHandle(out);
    }
    CloseHandle(in);
    if (!ok) return false;
    while (got && (buf[got - 1] == L'\n' || buf[got - 1] == L'\r')) --got;
    password = wide_to_utf8(buf, got);
    SecureZeroMemory(buf, sizeof(buf));
    return true;
}

void write_stdout(const std::string& s) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) return;
    DWORD n = 0;
    WriteFile(h, s.data(), static_cast<DWORD>(s.size()), &n, nullptr);
}

void catch_interrupt() {
    SetConsoleCtrlHandler(on_console_event, TRUE);
}

bool interrupted() {
    return g_interrupted.load();
}

} // namespace fastlog::platform
