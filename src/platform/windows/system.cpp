
#include "../platform.hpp"

#ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <wininet.h>

namespace fastlog::platform {

std::string wide_to_utf8(const wchar_t* w, size_t n) {
    if (n == 0) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(n), out.data(), len, nullptr, nullptr);
    return out;
}

void init_console() {
    // utf-8 console instead of the OEM codepage
    SetConsoleOutputCP(CP_UTF8);
}

bool stdout_supports_color() {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) return false; // redirected
    if (mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) return true;
    return SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0; // fails before win10
}

std::vector<std::string> utf8_args(int argc, char* argv[]) {
    // argv is ANSI, CJK folder names on a western system just die
    std::vector<std::string> args;
    int wargc = 0;
    if (LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc)) {
        for (int i = 1; i < wargc; ++i) args.push_back(wide_to_utf8(wargv[i], wcslen(wargv[i])));
        LocalFree(wargv);
        return args;
    }
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    return args;
}

std::filesystem::path native_path(const std::filesystem::path& p) {
    if (p.native().rfind(L"\\\\?\\", 0) == 0) return p;
    std::error_code ec;
    const std::filesystem::path abs = std::filesystem::absolute(p, ec);
    if (ec) return p;
    // \\?\ turns off normalization so resolve .. and / first
    const std::wstring w = abs.lexically_normal().make_preferred().native();
    if (w.rfind(L"\\\\", 0) == 0) return std::filesystem::path(L"\\\\?\\UNC\\" + w.substr(2));
    return std::filesystem::path(L"\\\\?\\" + w);
}

bool fetch_latest_version(const char* github_repo, std::string& version, std::string& error) {
    // PRECONFIG = use the proxy settings
    HINTERNET inet = InternetOpenA("FastLog", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    if (!inet) {
        error = "WinINet is not available";
        return false;
    }
    DWORD timeout = 10000;
    InternetSetOptionA(inet, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
    InternetSetOptionA(inet, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));
    InternetSetOptionA(inet, INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));
    const std::string url = std::string("https://api.github.com/repos/") + github_repo + "/releases/latest";
    HINTERNET conn = InternetOpenUrlA(inet, url.c_str(),
                                      "Accept: application/vnd.github+json\r\nUser-Agent: FastLog\r\n",
                                      static_cast<DWORD>(-1),
                                      INTERNET_FLAG_SECURE | INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_COOKIES, 0);
    if (!conn) {
        const DWORD e = GetLastError();
        InternetCloseHandle(inet);
        error = e == ERROR_INTERNET_TIMEOUT ? "no answer from GitHub within 10 s"
                                            : "no connection to api.github.com (error " + std::to_string(e) + ")";
        return false;
    }
    DWORD status = 0, len = sizeof(status);
    HttpQueryInfoA(conn, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &len, nullptr);
    std::string response;
    char buffer[4096];
    DWORD got = 0;
    while (InternetReadFile(conn, buffer, sizeof(buffer), &got) && got > 0 && response.size() < (1u << 20)) {
        response.append(buffer, got);
    }
    InternetCloseHandle(conn);
    InternetCloseHandle(inet);
    if (status == 404) {
        error = "no release has been published yet";
        return false;
    }
    if (status == 403 || status == 429) {
        error = "GitHub refused the request (rate limit, HTTP " + std::to_string(status) + "); try again later";
        return false;
    }
    if (status != 200) {
        error = "GitHub answered HTTP " + std::to_string(status);
        return false;
    }
    // poor man's json parsing, good enough for tag_name
    size_t pos = response.find("\"tag_name\"");
    if (pos != std::string::npos) pos = response.find(':', pos);
    if (pos != std::string::npos) pos = response.find('"', pos);
    const size_t end = pos == std::string::npos ? pos : response.find('"', pos + 1);
    if (end == std::string::npos) {
        error = "unexpected answer from GitHub";
        return false;
    }
    version = response.substr(pos + 1, end - pos - 1);
    if (!version.empty() && (version[0] == 'v' || version[0] == 'V')) version.erase(0, 1);
    return !version.empty();
}

} // namespace fastlog::platform
