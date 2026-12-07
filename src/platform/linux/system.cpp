// Linux process setup, command line, paths and the update check.

#include "../platform.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

namespace fastlog::platform {

void init_console() {
    // Terminals are UTF-8 already; nothing to do.
}

bool stdout_supports_color() {
    if (!isatty(STDOUT_FILENO)) return false;
    const char* term = std::getenv("TERM");
    return term && std::strcmp(term, "dumb") != 0;
}

std::vector<std::string> utf8_args(int argc, char* argv[]) {
    return std::vector<std::string>(argv + 1, argv + argc);
}

std::filesystem::path native_path(const std::filesystem::path& p) {
    return p;
}

std::string fetch_latest_version(const char* github_repo) {
    // No HTTP client in the standard library; use curl if it's installed
    // (it is on practically every distribution). The command is built only
    // from compile-time constants, never from user input.
    const std::string cmd = std::string("curl -fsSL --max-time 10 -H 'Accept: application/vnd.github.v3+json' "
                                        "'https://api.github.com/repos/") +
                            github_repo + "/releases/latest' 2>/dev/null";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return "";
    std::string response;
    char buffer[4096];
    size_t got;
    while ((got = fread(buffer, 1, sizeof(buffer), p)) > 0) response.append(buffer, got);
    pclose(p);

    size_t pos = response.find("\"tag_name\"");
    if (pos == std::string::npos) return "";
    pos = response.find('"', pos + 10);
    if (pos == std::string::npos) return "";
    const size_t end = response.find('"', pos + 1);
    if (end == std::string::npos) return "";
    std::string tag = response.substr(pos + 1, end - pos - 1);
    if (!tag.empty() && tag[0] == 'v') tag.erase(0, 1);
    return tag;
}

} // namespace fastlog::platform
