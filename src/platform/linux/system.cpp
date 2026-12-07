// Linux process setup, command line, paths and the update check.

#include "../platform.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/wait.h>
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

bool fetch_latest_version(const char* github_repo, std::string& version, std::string& error) {
    // No HTTP client in the standard library; use curl if it's installed
    // (it is on practically every distribution). The command is built only
    // from compile-time constants, never from user input. The HTTP status
    // comes last, on its own line.
    const std::string cmd = std::string("curl -sSL --max-time 10 -H 'Accept: application/vnd.github+json' "
                                        "-H 'User-Agent: FastLog' -w '\\n%{http_code}' "
                                        "'https://api.github.com/repos/") +
                            github_repo + "/releases/latest' 2>/dev/null";
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) {
        error = "cannot start curl";
        return false;
    }
    std::string response;
    char buffer[4096];
    size_t got;
    while ((got = fread(buffer, 1, sizeof(buffer), p)) > 0 && response.size() < (1u << 20)) response.append(buffer, got);
    const int rc = pclose(p);
    const size_t nl = response.rfind('\n');
    const std::string code = nl == std::string::npos ? response : response.substr(nl + 1);
    if (response.empty() || (rc != 0 && code.empty())) {
        error = WIFEXITED(rc) && WEXITSTATUS(rc) == 127 ? "curl is not installed"
                                                         : "no connection to api.github.com (or no answer within 10 s)";
        return false;
    }
    if (code == "000") {
        error = "no connection to api.github.com (or no answer within 10 s)";
        return false;
    }
    if (code == "404") {
        error = "no release has been published yet";
        return false;
    }
    if (code == "403" || code == "429") {
        error = "GitHub refused the request (rate limit, HTTP " + code + "); try again later";
        return false;
    }
    if (code != "200") {
        error = "GitHub answered HTTP " + code;
        return false;
    }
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
