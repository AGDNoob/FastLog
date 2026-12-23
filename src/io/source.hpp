#pragma once

// stdin and remote files (http, ftp, sftp). everything gets copied to a temp
// file and analyzed like a normal log; live mode only pulls the new bytes.
// uses curl and the system's sftp so we don't ship our own TLS/SSH stack.
// passwords never go on a command line (curl reads stdin, ssh asks us via askpass)

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fastlog::io {

bool is_source(const std::string& arg);

std::vector<std::string> listed_files(const std::string& text);
bool wildcard(const char* pattern, const char* name);

class Source {
public:
    enum class Kind { Stdin, Curl, Sftp };
    enum class Change { None, Grew, Replaced, Failed };

    static std::shared_ptr<Source> open(const std::string& arg, std::string& error);

    // a folder or a pattern on an sftp/ftp server. only files, no subfolders.
    // fetch()/update()/live work on all files found the first time
    bool is_listing() const noexcept { return listing_; }
    std::vector<std::shared_ptr<Source>> parts() const;
    std::vector<std::string> list(std::string& error);
    std::shared_ptr<Source> open_entry(const std::string& name, std::string& error) const;
    ~Source();
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;

    Kind kind() const noexcept { return kind_; }
    const std::string& display() const noexcept { return display_; } // no password in it
    const std::string& name() const noexcept { return name_; }
    const std::string& user() const noexcept { return user_; }
    const std::string& host() const noexcept { return host_; }
    const std::filesystem::path& local_path() const noexcept { return local_; }
    // sftp can still use a key
    bool lacks_password() const noexcept { return kind_ != Kind::Stdin && !user_.empty() && password_.empty(); }
    void set_password(const std::string& password) { password_ = password; }
    void set_user(const std::string& user);

    // stdin with idle_ms > 0: stops waiting after idle_ms of silence and keeps
    // reading in the background
    bool fetch(std::string& error, const std::function<void(uint64_t)>& progress = {}, unsigned idle_ms = 0);
    bool fetched() const noexcept { return fetched_; }

    // new bytes only, or everything again if it shrank / got replaced
    Change update(std::string& error);

    // keeps retrying, errors go to last_error()
    void start_live(unsigned interval_ms);
    void stop_live();
    bool live() const noexcept { return pump_.joinable() || kind_ == Kind::Stdin; }
    bool ended() const;
    uint64_t size() const;
    std::string last_error() const;

private:
    Source() = default;
    struct CurlResult {
        int rc = -1;
        int code = 0; // HTTP status or last FTP reply
        std::string message;
    };
    struct StdinState;

    bool full_copy(std::string& error, const std::function<void(uint64_t)>& progress);
    // UINT64_MAX if we can't tell
    uint64_t remote_size();
    // would leave less than kMinFreeBytes on this machine
    bool room_for(uint64_t need, std::string& error) const;
    bool low_space(uint64_t extra = 0) const;
    std::string full_message() const;
    int sftp_transfer(const std::string& command, std::string& errors, bool& disk_full,
                      const std::function<void(uint64_t)>& progress);
    CurlResult run_curl(const std::string& extra_config, const std::function<bool(const char*, size_t)>& sink);
    int run_sftp(const std::string& command, std::string& errors,
                 const std::function<bool(const char*, size_t)>& out = {});
    std::string curl_error(const CurlResult& r) const;
    std::string sftp_error(const std::string& errors) const;
    void start_stdin();
    bool wait_stdin(std::string& error, const std::function<void(uint64_t)>& progress, unsigned idle_ms);

    Kind kind_ = Kind::Stdin;
    std::string scheme_, display_, name_, user_, password_, host_, port_, url_, remote_path_;
    bool listing_ = false;
    mutable std::mutex parts_mu_;
    std::vector<std::shared_ptr<Source>> parts_;
    bool expand(std::string& error);
    std::string dir_url_; // ends in "/", no password
    std::filesystem::path local_, program_;

    std::mutex transfer_mu_;
    std::atomic<uint64_t> size_{0};
    std::atomic<bool> fetched_{false};
    std::atomic<bool> cancel_{false};
    uint64_t space_needed_ = 0; // live mode, after the disk was full

    std::thread pump_;
    std::mutex pump_mu_;
    std::condition_variable pump_cv_;
    bool pump_stop_ = false;
    mutable std::mutex error_mu_;
    std::string last_error_;

    std::shared_ptr<StdinState> stdin_;
};

// ssh calls us back as askpass (FASTLOG_ASKPASS set). only passwords and
// passphrases, never yes/no host key questions
bool askpass_requested();
int askpass_main(const std::vector<std::string>& args, bool terminal);

} // namespace fastlog::io
