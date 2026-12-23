#pragma once
// ssh://user@host/path: put our own static linux binary on the server
// (~/.cache/fastlog, sha256 checked every time), run it there, only results
// come back. checks first: linux x86-64, sha256sum, free space. runs as the
// user, niced, read only

#include "../platform/platform.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace fastlog::io {

bool is_ssh_url(const std::string& arg);

// the host ends up as an argument of ssh/sftp. "-Dcalc" is not a host
bool valid_host(const std::string& host);

struct SshTarget {
    std::string user, password, host, port;
    std::string path; // absolute or relative to home
    std::string display; // no password
};

// "/~/" = home
bool parse_ssh_url(const std::string& url, SshTarget& t, std::string& error);

// $FASTLOG_AGENT, else fastlog-linux (or fastlog on linux) next to us
std::filesystem::path agent_program(std::string& error);

class SshAgent {
public:
    // checks the server, copies the binary if needed, starts it with args.
    // afterwards process() is wired to it
    bool start(const SshTarget& t, const std::vector<std::string>& args, bool terminal, std::string& error,
               const std::function<void(const std::string&)>& status = {},
               std::function<void(const char*, size_t)> on_stderr = {});
    platform::Process& process() { return proc_; }
    // stuff that came in together with the start message
    std::string take_pending() { return std::move(pending_); }
    std::string failure(const std::string& host) const;
    static std::string describe(const std::string& ssh_errors, const std::string& host);

private:
    platform::Process proc_;
    std::string pending_;
    std::shared_ptr<std::atomic<bool>> running_ = std::make_shared<std::atomic<bool>>(false);
};

bool remove_agent(const SshTarget& t, bool& removed, std::string& error);

std::string shell_quote(const std::string& s);

} // namespace fastlog::io
