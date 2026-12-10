#include "remote.hpp"

#include "../io/ssh.hpp"
#include "../io/temp_files.hpp"
#include "../platform/platform.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <thread>

namespace fastlog::cli {

namespace {

bool takes_value(const std::string& a) {
    static const char* with_value[] = {"-e", "-r", "-a", "-x", "-m", "-j", "-A", "-B", "-C"};
    for (const char* w : with_value) {
        if (a == w) return true;
    }
    if (a.size() > 2 && a[0] == '-' && a[1] == '-' && a.find('=') == std::string::npos) {
        static const char* long_with_value[] = {"--search", "--regex", "--all-of", "--exclude", "--max-count",
                                                "--threads", "--and", "--context", "--where", "--level",
                                                "--since", "--until", "--top", "--tail", "--user", "--interval",
                                                "--glob", "--baseline", "--save-baseline", "--color"};
        for (const char* w : long_with_value) {
            if (a == w) return true;
        }
    }
    return false;
}

} // namespace

int remove_agent_main(const std::string& url, const std::string& user) {
    io::SshTarget t;
    std::string error;
    std::string u = url;
    if (u.find('/', 6) == std::string::npos) u += "/";
    if (!io::parse_ssh_url(u, t, error) && !io::parse_ssh_url(u + "~", t, error)) {
        std::cerr << "Error: " << error << "\n";
        return 2;
    }
    if (!user.empty()) t.user = user;
    if (t.password.empty()) {
        if (const char* pw = std::getenv("FASTLOG_PASSWORD"); pw && *pw) t.password = pw;
    }
    bool removed = false;
    if (!io::remove_agent(t, removed, error)) {
        std::cerr << "Error: " << error << "\n";
        return 2;
    }
    std::cout << (removed ? "Removed FastLog from " : "FastLog was not on ") << t.host << "\n";
    return 0;
}

int run_on_server(const std::vector<std::string>& args, const std::string& user, bool color) {
    io::SshTarget target;
    std::vector<std::string> remote = {"--agent", color ? "--color=always" : "--color=never"};
    bool paths_only = false;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        if (!paths_only && a == "--") {
            paths_only = true;
            remote.push_back(a);
            continue;
        }
        const bool is_path = paths_only || a.empty() || a[0] != '-' || a == "-";
        if (!is_path) {
            if (a == "--user" || a.rfind("--user=", 0) == 0) {
                if (a == "--user") ++i;
                continue;
            }
            if (a == "--baseline" || a == "--save-baseline" || a.rfind("--baseline=", 0) == 0 ||
                a.rfind("--save-baseline=", 0) == 0) {
                std::cerr << "Error: --baseline and --save-baseline can't be used with ssh:// yet\n";
                return 2;
            }
            remote.push_back(a);
            if (takes_value(a) && i + 1 < args.size()) remote.push_back(args[++i]);
            continue;
        }
        if (!io::is_ssh_url(a)) {
            std::cerr << "Error: ssh:// paths can't be mixed with local files, standard input or other URLs in one "
                         "call: "
                      << a << "\n";
            return 2;
        }
        io::SshTarget t;
        std::string error;
        if (!io::parse_ssh_url(a, t, error)) {
            std::cerr << "Error: " << error << "\n";
            return 2;
        }
        if (t.user.empty()) t.user = user;
        if (target.host.empty()) {
            target = t;
        } else if (t.host != target.host || t.port != target.port || t.user != target.user) {
            std::cerr << "Error: all ssh:// paths of one call must be on the same server (and user); "
                         "run FastLog once per server\n";
            return 2;
        }
        // "-name" would be an option over there
        remote.push_back(!t.path.empty() && t.path[0] == '-' ? "./" + t.path : t.path);
    }
    if (target.password.empty()) {
        if (const char* pw = std::getenv("FASTLOG_PASSWORD"); pw && *pw) target.password = pw;
    }

    platform::catch_interrupt();
    const bool show = platform::stderr_is_terminal();
    bool shown = false;
    auto status = [&](const std::string& s) {
        if (!show) return;
        if (s.empty()) {
            if (shown) std::fprintf(stderr, "\r%70s\r", "");
            shown = false;
            return;
        }
        std::fprintf(stderr, "\r%-70s", (s + " ...").c_str());
        std::fflush(stderr);
        shown = true;
    };
    io::SshAgent agent;
    std::string error;
    if (!agent.start(target, remote, true, error, status, [](const char* p, size_t n) {
            std::fwrite(p, 1, n, stderr);
            std::fflush(stderr);
        })) {
        status("");
        if (platform::interrupted()) return 130;
        std::cerr << "Error: " << error << "\n";
        return 2;
    }
    std::atomic<bool> done{false};
    std::thread watcher([&] {
        while (!done) {
            if (platform::interrupted()) {
                agent.process().kill();
                return;
            }
            platform::sleep_ms(100);
        }
    });
    const std::string first = agent.take_pending();
    std::fwrite(first.data(), 1, first.size(), stdout);
    std::vector<char> buf(256 * 1024);
    for (;;) {
        const size_t n = agent.process().read(buf.data(), buf.size());
        if (n == 0) break;
        std::fwrite(buf.data(), 1, n, stdout);
        std::fflush(stdout);
    }
    const int rc = agent.process().wait();
    done = true;
    watcher.join();
    if (platform::interrupted()) return 130;
    if (rc == 255 || rc < 0) { // ssh itself failed
        std::cerr << "Error: " << agent.failure(target.host) << "\n";
        return 2;
    }
    return rc;
}

void agent_mode_started() {
    // stdin is the connection, when it closes we're done
    std::thread([] {
        char b[4096];
        while (platform::read_stdin(b, sizeof(b)) > 0) {
        }
        io::remove_all_temp_files();
        std::_Exit(130);
    }).detach();
}

} // namespace fastlog::cli
