#include "ssh.hpp"

#include "sha256.hpp"
#include "temp_files.hpp"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace fastlog::io {

namespace {

std::string percent_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out += static_cast<char>(std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

bool has(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }

// runs as `sh -c` on the server so the login shell doesn't matter. checks,
// receives the binary if needed, then execs it. talks to us via "FLBOOT "
// lines. $1 = sha256, $2 = size. NO single quotes or "!" in here, the whole
// thing is one single-quoted word
const char* kBootScript =
    "h=$1; n=$2; shift 2; "
    "case \"$(uname -s)/$(uname -m)\" in Linux/x86_64|Linux/amd64) ;; "
    "*) echo \"FLBOOT unsupported $(uname -s) $(uname -m)\"; exit 3;; esac; "
    "d=\"${XDG_CACHE_HOME:-$HOME/.cache}/fastlog\"; f=\"$d/fastlog-$h\"; "
    "if [ -x \"$f\" ] && [ \"$(sha256sum \"$f\" 2>/dev/null | cut -c1-64)\" = \"$h\" ]; then :; else "
    "command -v sha256sum >/dev/null 2>&1 || { echo \"FLBOOT nosha\"; exit 3; }; "
    "umask 077; mkdir -p \"$d\" || { echo \"FLBOOT nodir $d\"; exit 3; }; "
    "a=$(df -Pk \"$d\" 2>/dev/null | tail -n 1 | tr -s \" \" | cut -d \" \" -f 4); "
    "[ \"${a:-0}\" -gt $((n / 1024 + 8192)) ] 2>/dev/null || { echo \"FLBOOT nospace ${a:-0}\"; exit 3; }; "
    "t=\"$d/.part.$$\"; echo \"FLBOOT send\"; head -c \"$n\" > \"$t\"; "
    "if [ \"$(sha256sum \"$t\" | cut -c1-64)\" = \"$h\" ]; then chmod 700 \"$t\" && mv -f \"$t\" \"$f\"; "
    "else rm -f \"$t\"; echo \"FLBOOT badsum\"; exit 3; fi; "
    "for o in \"$d\"/fastlog-*; do [ \"$o\" = \"$f\" ] || rm -f \"$o\"; done; fi; "
    "p=\"\"; nice -n 10 true 2>/dev/null && p=\"nice -n 10\"; "
    "ionice -c 2 -n 7 true 2>/dev/null && p=\"$p ionice -c 2 -n 7\"; "
    "echo \"FLBOOT ready\"; exec $p \"$f\" \"$@\"";

} // namespace

bool is_ssh_url(const std::string& arg) {
    return arg.size() > 6 && (arg.compare(0, 6, "ssh://") == 0 || arg.compare(0, 6, "SSH://") == 0);
}

// same rules as openssh. aliases from ~/.ssh/config can look funny, so no whitelist
bool valid_host(const std::string& host) {
    if (host.empty() || host[0] == '-') return false;
    for (char c : host) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isspace(u) || std::iscntrl(u) || std::strchr("'`\"$\\;&<>|(){}", c)) return false;
    }
    return true;
}

bool parse_ssh_url(const std::string& url, SshTarget& t, std::string& error) {
    t = SshTarget();
    if (!is_ssh_url(url)) {
        error = "not an ssh:// URL: " + url;
        return false;
    }
    const std::string rest = url.substr(6);
    const size_t slash = rest.find('/');
    const std::string authority = rest.substr(0, slash);
    std::string hostport = authority;
    const size_t at = authority.rfind('@');
    if (at != std::string::npos) {
        const std::string userinfo = authority.substr(0, at);
        hostport = authority.substr(at + 1);
        const size_t colon = userinfo.find(':');
        t.user = percent_decode(userinfo.substr(0, colon));
        if (colon != std::string::npos) t.password = percent_decode(userinfo.substr(colon + 1));
    }
    if (!hostport.empty() && hostport[0] == '[') {
        const size_t close = hostport.find(']');
        t.host = hostport.substr(1, close == std::string::npos ? std::string::npos : close - 1);
        if (close != std::string::npos && close + 1 < hostport.size() && hostport[close + 1] == ':') {
            t.port = hostport.substr(close + 2);
        }
    } else {
        const size_t colon = hostport.rfind(':');
        t.host = hostport.substr(0, colon);
        if (colon != std::string::npos) t.port = hostport.substr(colon + 1);
    }
    if (t.host.empty()) {
        error = "no server name in " + url;
        return false;
    }
    if (!valid_host(t.host)) {
        error = "not a server name: " + t.host;
        return false;
    }
    for (char c : t.port) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
            error = "not a port number: " + t.port;
            return false;
        }
    }
    std::string path = slash == std::string::npos ? "" : percent_decode(rest.substr(slash));
    if (path.rfind("/~/", 0) == 0) path = path.substr(3); // relative to home
    else if (path == "/~") path = ".";
    if (path.empty() || path == "/") {
        error = "the URL must name a file or folder on the server: " + url;
        return false;
    }
    t.path = path;
    t.display = "ssh://" + (t.user.empty() ? "" : t.user + "@") + hostport +
                (slash == std::string::npos ? "" : rest.substr(slash));
    return true;
}

std::filesystem::path agent_program(std::string& error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (const char* env = std::getenv("FASTLOG_AGENT"); env && *env) {
        const fs::path p = fs::u8path(env);
        if (fs::is_regular_file(p, ec)) return p;
        error = "FASTLOG_AGENT names no file: " + std::string(env);
        return {};
    }
    const fs::path dir = platform::self_path().parent_path();
    for (const char* name : {"fastlog-linux", "fastlog-linux-x86_64"}) {
        if (fs::is_regular_file(dir / name, ec)) return dir / name;
    }
#if defined(__linux__) && defined(__x86_64__)
    if (fs::is_regular_file(dir / "fastlog", ec)) return dir / "fastlog";
#endif
    error = "the Linux version of FastLog (fastlog-linux) is missing next to this program; it is what runs on the server";
    return {};
}

std::string shell_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out + "'";
}

namespace {

bool ssh_spec(const SshTarget& t, const std::string& command, platform::ProcessSpec& spec, std::string& error) {
    const std::filesystem::path ssh = platform::find_program("ssh");
    if (ssh.empty()) {
        error = "ssh (the OpenSSH client) is not installed; on Windows 10/11 it is the optional feature \"OpenSSH Client\"";
        return false;
    }
    // -T: binary data, no tty. BatchMode=no so we can ask for passwords (askpass).
    // LogLevel=INFO: windows ssh with ConnectTimeout says NOTHING on a refused
    // connection at ERROR. took a while to figure that one out
    spec.args = {ssh.u8string(), "-T", "-e", "none", "-oBatchMode=no", "-oStrictHostKeyChecking=accept-new",
                 "-oNumberOfPasswordPrompts=1", "-oConnectTimeout=20", "-oServerAliveInterval=15",
                 "-oServerAliveCountMax=4", "-oLogLevel=INFO"};
    if (!t.port.empty()) {
        spec.args.push_back("-p");
        spec.args.push_back(t.port);
    }
    if (!t.user.empty()) spec.args.push_back("-oUser=" + t.user);
    spec.args.push_back("--");
    spec.args.push_back(t.host);
    spec.args.push_back(command);
    const std::string self = platform::self_path().u8string();
    spec.env = {{"SSH_ASKPASS", self}, {"SSH_ASKPASS_REQUIRE", "force"}, {"FASTLOG_ASKPASS", "1"}};
    if (!t.password.empty()) spec.env.push_back({"FASTLOG_ASKPASS_SECRET", t.password});
    if (!std::getenv("DISPLAY")) spec.env.push_back({"DISPLAY", ":0"});
    return true;
}

} // namespace

bool remove_agent(const SshTarget& t, bool& removed, std::string& error) {
    // only our own folder, only our files
    static const char* kRemove =
        "d=\"${XDG_CACHE_HOME:-$HOME/.cache}/fastlog\"; "
        "if [ -d \"$d\" ]; then rm -f \"$d\"/fastlog-* \"$d\"/.part.*; rmdir \"$d\" 2>/dev/null; "
        "echo FLREMOVED yes; else echo FLREMOVED none; fi";
    platform::ProcessSpec spec;
    if (!ssh_spec(t, std::string("sh -c ") + shell_quote(kRemove), spec, error)) return false;
    platform::Process p;
    if (!p.start(spec, error)) return false;
    std::string out;
    std::vector<char> chunk(4096);
    for (size_t n; (n = p.read(chunk.data(), chunk.size())) > 0 && out.size() < (1u << 20);) out.append(chunk.data(), n);
    p.wait();
    if (out.find("FLREMOVED yes") != std::string::npos) removed = true;
    else if (out.find("FLREMOVED none") != std::string::npos) removed = false;
    else {
        error = SshAgent::describe(p.errors(), t.host);
        return false;
    }
    return true;
}

bool SshAgent::start(const SshTarget& t, const std::vector<std::string>& args, bool terminal, std::string& error,
                     const std::function<void(const std::string&)>& status,
                     std::function<void(const char*, size_t)> on_stderr) {
    const std::filesystem::path agent = agent_program(error);
    if (agent.empty()) return false;
    const std::string hash = sha256_file(agent);
    std::error_code ec;
    const uint64_t size = std::filesystem::file_size(agent, ec);
    if (hash.empty() || ec) {
        error = "can't read " + agent.u8string();
        return false;
    }

    std::string command = "sh -c " + shell_quote(kBootScript) + " fastlog " + hash + " " + std::to_string(size);
    for (const std::string& a : args) command += " " + shell_quote(a);

    platform::ProcessSpec spec;
    if (!ssh_spec(t, command, spec, error)) return false;

    if (status) status("connecting to " + t.host);
    auto running = running_;
    if (!proc_.start(spec, error, [running, on_stderr](const char* p, size_t n) {
            if (*running && on_stderr) on_stderr(p, n);
        })) {
        return false;
    }
    // skip whatever login scripts print before our start messages
    std::string buf;
    std::vector<char> chunk(64 * 1024);
    for (;;) {
        const size_t nl = buf.find('\n');
        if (nl == std::string::npos) {
            if (buf.size() > (1u << 20)) buf.erase(0, buf.size() - 4096);
            const size_t n = proc_.read(chunk.data(), chunk.size());
            if (n == 0) {
                proc_.wait();
                error = failure(t.host);
                return false;
            }
            buf.append(chunk.data(), n);
            continue;
        }
        std::string line = buf.substr(0, nl);
        buf.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("FLBOOT ", 0) != 0) continue;
        const std::string msg = line.substr(7);
        if (msg == "ready") break;
        if (msg == "send") {
            if (status) status("copying FastLog to " + t.host + " (" + size_text(size) + ", once)");
            platform::InputFile in;
            bool ok = in.open(platform::native_path(agent));
            std::vector<char> data(1 << 20);
            uint64_t off = 0;
            while (ok && off < size) {
                const size_t n = in.read_at(off, data.data(), static_cast<size_t>(std::min<uint64_t>(data.size(), size - off)));
                if (n == 0) break;
                ok = proc_.write(data.data(), n);
                off += n;
            }
            if (!ok || off != size) {
                proc_.kill();
                proc_.wait();
                error = t.host + ": copying FastLog to the server failed";
                return false;
            }
            continue;
        }
        proc_.wait();
        if (msg.rfind("unsupported", 0) == 0) {
            error = t.host + ": FastLog runs on Linux servers with x86-64 processors; this one is " + msg.substr(12) +
                    ". Use sftp:// to copy the log instead";
        } else if (msg == "nosha") {
            error = t.host + ": the server has no sha256sum (coreutils), which is needed to check FastLog's program";
        } else if (msg.rfind("nodir", 0) == 0) {
            error = t.host + ": can't create the folder " + msg.substr(6);
        } else if (msg.rfind("nospace", 0) == 0) {
            error = t.host + ": not enough space in the home folder for FastLog's program (" +
                    size_text(size + (8u << 20)) + " needed, " +
                    size_text(std::strtoull(msg.c_str() + 8, nullptr, 10) * 1024) + " free)";
        } else if (msg == "badsum") {
            error = t.host + ": FastLog's program arrived damaged (checksum differs); try again";
        } else {
            error = t.host + ": " + msg;
        }
        return false;
    }
    pending_ = std::move(buf);
    *running_ = true;
    if (status) status("");
    return true;
}

std::string SshAgent::failure(const std::string& host) const { return describe(proc_.errors(), host); }

std::string SshAgent::describe(const std::string& e, const std::string& host) {
    const std::string where = host + ": ";
    if (has(e, "Permission denied")) return where + "login failed (user name, password or key wrong)";
    if (has(e, "Could not resolve hostname")) return where + "unknown server name";
    if (has(e, "IDENTIFICATION HAS CHANGED") || has(e, "Host key verification failed")) {
        return where + "the server's host key changed or isn't trusted; check it with ssh first";
    }
    if (has(e, "Connection refused")) return where + "connection refused (no SSH server on that port?)";
    if (has(e, "timed out")) return where + "no answer (timeout)";
    if (has(e, "closed by remote host")) return where + "the connection was dropped; try again";
    if (has(e, "Connection closed by") || has(e, "Connection reset") || has(e, "kex_exchange_identification")) {
        return where + "the server closed the connection (overloaded, or this address is blocked?); try again";
    }
    if (has(e, "This service allows sftp connections only") || has(e, "only sftp")) {
        return where + "this account allows SFTP only, no programs; use sftp:// to copy the log instead";
    }
    std::string last;
    size_t a = 0;
    while (a < e.size()) {
        size_t b = e.find('\n', a);
        if (b == std::string::npos) b = e.size();
        std::string l = e.substr(a, b - a);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (!l.empty()) last = l;
        a = b + 1;
    }
    if (!last.empty()) return where + last;
    return where + "the connection was closed (login failed, or the account may not run programs)";
}

} // namespace fastlog::io
