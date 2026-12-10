#pragma once

// Logs that aren't local files: standard input ("-") and files on other
// machines (http://, https://, ftp://, ftps://, sftp://). Each is copied to
// a local temporary file, which is then analyzed and followed like any
// other log. In live mode the copy is kept up to date in the background,
// and only the new bytes are transferred.
//
// The transfers use programs that come with the system: curl for HTTP and
// FTP (part of Windows 10/11 and of practically every Linux) and the
// OpenSSH sftp client (Windows 10/11, Linux). Passwords never appear on a
// command line: curl reads them from its standard input, and ssh asks
// FastLog itself for them (FastLog is its "askpass" program, see
// askpass_main()).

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

// "-" (standard input) or a URL that FastLog can read.
bool is_source(const std::string& arg);

class Source {
public:
    enum class Kind { Stdin, Curl, Sftp };
    enum class Change { None, Grew, Replaced, Failed };

    // nullptr and `error` if `arg` can't be used (unknown scheme, no file
    // name, curl or sftp not installed, standard input given twice).
    static std::shared_ptr<Source> open(const std::string& arg, std::string& error);

    // A folder ("sftp://host/var/log/") or a pattern ("sftp://host/var/log/
    // *.log", * and ? in the file name) on an SFTP or FTP server: list()
    // gives the files in it (not its subfolders) that match, open_entry()
    // a Source for one of them, with the same login. fetch(), update(),
    // size() and live mode of a listing work on all its files (parts()),
    // the files found the first time.
    bool is_listing() const noexcept { return listing_; }
    std::vector<std::shared_ptr<Source>> parts() const;
    std::vector<std::string> list(std::string& error);
    std::shared_ptr<Source> open_entry(const std::string& name, std::string& error) const;
    ~Source();
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;

    Kind kind() const noexcept { return kind_; }
    const std::string& display() const noexcept { return display_; } // the URL without a password, or "stdin"
    const std::string& name() const noexcept { return name_; }       // its file name, or "stdin"
    const std::string& user() const noexcept { return user_; }
    const std::string& host() const noexcept { return host_; }
    const std::filesystem::path& local_path() const noexcept { return local_; }
    // A user name is given but no password: HTTP and FTP need one, SFTP
    // may also log in with a key.
    bool lacks_password() const noexcept { return kind_ != Kind::Stdin && !user_.empty() && password_.empty(); }
    void set_password(const std::string& password) { password_ = password; }
    void set_user(const std::string& user);

    // Copies everything there is now. Standard input: up to its end, or,
    // with idle_ms > 0, until nothing more came for idle_ms (it is then
    // read on in the background, as in live mode). `progress` gets the
    // number of bytes received, about four times a second.
    bool fetch(std::string& error, const std::function<void(uint64_t)>& progress = {}, unsigned idle_ms = 0);
    bool fetched() const noexcept { return fetched_; }

    // Brings the copy up to date: the new bytes only, or everything again
    // if the file got shorter or was replaced. Not for standard input.
    Change update(std::string& error);

    // Live mode: update() every interval_ms in the background (standard
    // input: everything is copied as it comes). Errors are kept for
    // last_error(); it keeps trying.
    void start_live(unsigned interval_ms);
    void stop_live();
    bool live() const noexcept { return pump_.joinable() || kind_ == Kind::Stdin; }
    bool ended() const; // standard input has ended
    uint64_t size() const; // bytes in the copy
    std::string last_error() const;

private:
    Source() = default;
    struct CurlResult {
        int rc = -1;   // curl's exit code
        int code = 0;  // HTTP status or last FTP reply
        std::string message;
    };
    struct StdinState;

    bool full_copy(std::string& error, const std::function<void(uint64_t)>& progress);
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
    std::string dir_url_; // a listing: the folder's URL, ending in "/" (no password)
    std::filesystem::path local_, program_;

    std::mutex transfer_mu_; // one transfer at a time
    std::atomic<uint64_t> size_{0};
    std::atomic<bool> fetched_{false};
    std::atomic<bool> cancel_{false};

    std::thread pump_;
    std::mutex pump_mu_;
    std::condition_variable pump_cv_;
    bool pump_stop_ = false;
    mutable std::mutex error_mu_;
    std::string last_error_;

    std::shared_ptr<StdinState> stdin_;
};

// FastLog started by ssh as its askpass program (the environment variable
// FASTLOG_ASKPASS is set). The program then only answers the prompt in
// args[0] and exits with the code askpass_main() returns: the password
// FastLog was given, or, if `terminal` and none was given, one typed on the
// terminal. Questions other than for a password or passphrase are refused.
bool askpass_requested();
int askpass_main(const std::vector<std::string>& args, bool terminal);

} // namespace fastlog::io
