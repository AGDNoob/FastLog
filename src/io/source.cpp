#include "source.hpp"

#include "../platform/platform.hpp"
#include "ssh.hpp"
#include "temp_files.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace fastlog::io {

namespace {

constexpr uint64_t kOverlap = 4096; // re-fetched to check the copy still matches

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string percent_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

std::string scheme_of(const std::string& arg) {
    const size_t p = arg.find("://");
    if (p == std::string::npos || p == 0 || p > 8) return {};
    const std::string s = lower(arg.substr(0, p));
    if (s == "http" || s == "https" || s == "ftp" || s == "ftps" || s == "sftp") return s;
    return {};
}

std::string curl_quote(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '\\' || c == '"') out += '\\';
        if (c == '\n' || c == '\r') continue;
        out += c;
    }
    return out + "\"";
}

// a newline (%0A) would start a second sftp command. ask me how I know
std::string sftp_quote(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '\n' || c == '\r') continue;
        if (c == '\\' || c == '"') out += '\\';
        out += c;
    }
    return out + "\"";
}

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    return s.substr(a);
}

std::vector<std::string> lines_of(const std::string& s) {
    std::vector<std::string> out;
    size_t a = 0;
    while (a < s.size()) {
        size_t b = s.find('\n', a);
        if (b == std::string::npos) b = s.size();
        std::string l = trim(s.substr(a, b - a));
        if (!l.empty()) out.push_back(std::move(l));
        a = b + 1;
    }
    return out;
}

bool contains(const std::string& s, const char* what) {
    return lower(s).find(lower(what)) != std::string::npos;
}

uint64_t file_size_or_0(const std::filesystem::path& p) {
    std::error_code ec;
    const auto n = std::filesystem::file_size(platform::native_path(p), ec);
    return ec ? 0 : n;
}

std::string read_part(const std::filesystem::path& p, uint64_t off, size_t n) {
    platform::InputFile f;
    if (!f.open(platform::native_path(p))) return {};
    std::string s(n, '\0');
    s.resize(f.read_at(off, s.data(), n));
    return s;
}

bool copy_from(const std::filesystem::path& src, uint64_t from, platform::OutputFile& out, uint64_t& written) {
    platform::InputFile f;
    if (!f.open(platform::native_path(src))) return false;
    std::vector<char> buf(1 << 20);
    for (uint64_t off = from; off < f.size();) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buf.size(), f.size() - off));
        const size_t got = f.read_at(off, buf.data(), want);
        if (got == 0 || !out.write(buf.data(), got)) return false;
        off += got;
        written += got;
    }
    return true;
}

// forward slashes on windows too
std::string slashed(const std::filesystem::path& p) {
    std::string s = p.u8string();
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

std::atomic<bool> g_stdin_taken{false};

} // namespace

bool is_source(const std::string& arg) {
    return arg == "-" || !scheme_of(arg).empty();
}

// stdin reader thread. can block forever while the writer runs, so it's never
// joined; state is shared_ptr'd and outlives the Source

struct Source::StdinState {
    std::mutex mu;
    std::condition_variable cv;
    platform::OutputFile out;
    uint64_t size = 0;
    bool started = false, ended = false, abandoned = false;
    std::string error;
    std::filesystem::path dir;
    std::chrono::steady_clock::time_point last_data = std::chrono::steady_clock::now();
};

void Source::start_stdin() {
    std::lock_guard<std::mutex> lock(stdin_->mu);
    if (stdin_->started) return;
    stdin_->started = true;
    stdin_->dir = local_.parent_path();
    if (!stdin_->out.create(platform::native_path(local_))) {
        stdin_->error = "can't write a temporary file: " + stdin_->out.describe_error();
        stdin_->ended = true;
        return;
    }
    std::thread([st = stdin_] {
        std::vector<char> buf(1 << 20);
        for (;;) {
            const size_t n = platform::read_stdin(buf.data(), buf.size());
            std::lock_guard<std::mutex> lock(st->mu);
            if (st->abandoned) return;
            if (n == 0) {
                st->out.close();
                st->ended = true;
                st->cv.notify_all();
                return;
            }
            const bool full = (st->size >> 26) != ((st->size + n) >> 26) && // every 64 MB
                              platform::free_space(st->dir) < kMinFreeBytes + n;
            if (full || !st->out.write(buf.data(), n)) {
                st->error = full ? "stopped: the disk is almost full (" + size_text(kMinFreeBytes) +
                                       " stays free); the input so far is shown"
                                 : "can't write a temporary file: " + st->out.describe_error();
                st->out.close();
                st->ended = true;
                st->cv.notify_all();
                return;
            }
            st->size += n;
            st->last_data = std::chrono::steady_clock::now();
            st->cv.notify_all();
        }
    }).detach();
}

bool Source::wait_stdin(std::string& error, const std::function<void(uint64_t)>& progress, unsigned idle_ms) {
    start_stdin();
    std::unique_lock<std::mutex> lock(stdin_->mu);
    for (;;) {
        if (stdin_->ended) break;
        if (idle_ms && stdin_->size > 0 &&
            std::chrono::steady_clock::now() - stdin_->last_data >= std::chrono::milliseconds(idle_ms)) {
            break;
        }
        if (platform::interrupted()) break;
        stdin_->cv.wait_for(lock, std::chrono::milliseconds(idle_ms ? std::min(idle_ms, 250u) : 250u));
        if (progress) {
            const uint64_t n = stdin_->size;
            lock.unlock();
            progress(n);
            lock.lock();
        }
    }
    size_ = stdin_->size;
    if (!stdin_->error.empty()) {
        error = stdin_->error;
        return false;
    }
    return true;
}

bool Source::ended() const {
    if (!stdin_) return false;
    std::lock_guard<std::mutex> lock(stdin_->mu);
    return stdin_->ended;
}

uint64_t Source::size() const {
    if (listing_) {
        uint64_t n = 0;
        for (const auto& p : parts()) n += p->size();
        return n;
    }
    if (stdin_) {
        std::lock_guard<std::mutex> lock(stdin_->mu);
        return stdin_->size;
    }
    return size_;
}

std::shared_ptr<Source> Source::open(const std::string& arg, std::string& error) {
    std::shared_ptr<Source> s(new Source);
    if (arg == "-") {
        if (g_stdin_taken.exchange(true)) {
            error = "standard input (-) can be given only once";
            return nullptr;
        }
        s->kind_ = Kind::Stdin;
        s->display_ = s->name_ = "stdin";
        s->stdin_ = std::make_shared<StdinState>();
        s->local_ = new_temp_file(".log");
        return s;
    }
    s->scheme_ = scheme_of(arg);
    if (s->scheme_.empty()) {
        error = "not a URL FastLog can read (http, https, ftp, ftps, sftp): " + arg;
        return nullptr;
    }
    const std::string rest = arg.substr(arg.find("://") + 3);
    const size_t slash = rest.find('/');
    const std::string authority = rest.substr(0, slash);
    std::string path = slash == std::string::npos ? "" : rest.substr(slash);
    std::string hostport = authority;
    const size_t at = authority.rfind('@');
    if (at != std::string::npos) {
        const std::string userinfo = authority.substr(0, at);
        hostport = authority.substr(at + 1);
        const size_t colon = userinfo.find(':');
        s->user_ = percent_decode(userinfo.substr(0, colon));
        if (colon != std::string::npos) s->password_ = percent_decode(userinfo.substr(colon + 1));
    }
    if (!hostport.empty() && hostport[0] == '[') { // [IPv6]:port
        const size_t close = hostport.find(']');
        s->host_ = hostport.substr(0, close == std::string::npos ? hostport.size() : close + 1);
        if (close != std::string::npos && close + 1 < hostport.size() && hostport[close + 1] == ':') {
            s->port_ = hostport.substr(close + 2);
        }
    } else {
        const size_t colon = hostport.rfind(':');
        s->host_ = hostport.substr(0, colon);
        if (colon != std::string::npos) s->port_ = hostport.substr(colon + 1);
    }
    if (s->host_.empty()) {
        error = "no server name in " + arg;
        return nullptr;
    }
    // sftp://-Dprogram/x used to START that program. yeah.
    if (!valid_host(s->host_)) {
        error = "not a server name: " + s->host_;
        return nullptr;
    }
    for (char c : s->port_) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
            error = "not a port number: " + s->port_;
            return nullptr;
        }
    }
    // "?" in ftp/sftp is a pattern, not a query
    const bool listable = s->scheme_ == "sftp" || s->scheme_ == "ftp" || s->scheme_ == "ftps";
    std::string bare_path = path.substr(0, path.find_first_of(listable ? "#" : "?#"));
    if (bare_path.empty()) bare_path = "/";
    const std::string last = bare_path.substr(bare_path.rfind('/') + 1);
    if (last.empty() || last.find_first_of("*?") != std::string::npos) {
        if (!listable) {
            error = "a web server can't list a folder; give the address of the log file: " + arg;
            return nullptr;
        }
        s->listing_ = true;
        s->dir_url_ = s->scheme_ + "://" + hostport + bare_path.substr(0, bare_path.rfind('/') + 1);
    }
    s->name_ = percent_decode(last);
    s->url_ = s->scheme_ + "://" + hostport + path;
    s->display_ = s->scheme_ + "://" + (s->user_.empty() ? "" : s->user_ + "@") + hostport + path;

    if (s->scheme_ == "sftp") {
        s->kind_ = Kind::Sftp;
        // sftp://host/~/logs/x = logs/x in home, like curl does it
        std::string p = percent_decode(s->listing_ ? bare_path.substr(0, bare_path.rfind('/') + 1) : bare_path);
        if (p.rfind("/~/", 0) == 0) p = p.substr(3);
        if (p.empty()) p = ".";
        if (p[0] == '-') p = "./" + p; // same story, for the get command
        s->remote_path_ = p;
        s->program_ = platform::find_program("sftp");
        if (s->program_.empty()) {
            error = "sftp (the OpenSSH client) is not installed; on Windows 10/11 it is the optional feature "
                    "\"OpenSSH Client\"";
            return nullptr;
        }
    } else {
        s->kind_ = Kind::Curl;
        s->program_ = platform::find_program("curl");
        if (s->program_.empty()) {
            error = "curl is not installed (it is needed for " + s->scheme_ + "://)";
            return nullptr;
        }
    }
    std::string ext = ".log";
    const size_t dot = s->name_.rfind('.');
    if (dot != std::string::npos && s->name_.size() - dot <= 6) {
        bool ok = true;
        for (size_t i = dot + 1; i < s->name_.size(); ++i) ok &= std::isalnum(static_cast<unsigned char>(s->name_[i])) != 0;
        if (ok && dot + 1 < s->name_.size()) ext = s->name_.substr(dot);
    }
    s->local_ = new_temp_file(ext);
    return s;
}

void Source::set_user(const std::string& user) {
    user_ = user;
    const size_t p = display_.find("://");
    if (p == std::string::npos) return;
    const std::string rest = url_.substr(url_.find("://") + 3);
    display_ = scheme_ + "://" + (user_.empty() ? "" : user_ + "@") + rest;
}

Source::~Source() {
    stop_live();
    if (stdin_) {
        std::lock_guard<std::mutex> lock(stdin_->mu);
        stdin_->abandoned = true;
        stdin_->out.close();
    }
    remove_temp_file(local_);
}

std::string Source::last_error() const {
    if (stdin_) {
        std::lock_guard<std::mutex> lock(stdin_->mu);
        return stdin_->error;
    }
    std::lock_guard<std::mutex> lock(error_mu_);
    return last_error_;
}

Source::CurlResult Source::run_curl(const std::string& extra_config,
                                    const std::function<bool(const char*, size_t)>& sink) {
    const bool http = scheme_ == "http" || scheme_ == "https";
    std::string cfg = "url = " + curl_quote(url_) + "\n";
    if (!user_.empty()) cfg += "user = " + curl_quote(user_ + ":" + password_) + "\n";
    cfg += "connect-timeout = 20\n"
           "speed-limit = 1\n"
           "speed-time = 60\n"
           "netrc-optional\n"
           "user-agent = \"FastLog\"\n"
           "proto = \"=http,https,ftp,ftps\"\n";
    if (http) cfg += "location\nproto-redir = \"=http,https\"\nfail\n";
    if (scheme_ == "ftps") cfg += "ssl-reqd\n";
    cfg += extra_config;
    platform::ProcessSpec spec;
    // -q first or ~/.curlrc gets read
    spec.args = {program_.u8string(), "-q", "-sS", "-K", "-", "-w", "%{stderr}\n%{response_code}\n"};
    spec.input = cfg;
    CurlResult r;
    std::string errors;
    r.rc = platform::run_process(spec, sink, errors, &cancel_);
    std::vector<std::string> ls = lines_of(errors);
    if (!ls.empty() && std::isdigit(static_cast<unsigned char>(ls.back()[0]))) {
        r.code = std::atoi(ls.back().c_str());
        ls.pop_back();
    }
    for (const auto& l : ls) r.message += (r.message.empty() ? "" : "; ") + l;
    if (r.rc == -1 && r.message.empty()) r.message = cancel_ ? "stopped" : errors;
    return r;
}

std::string Source::curl_error(const CurlResult& r) const {
    const std::string where = host_ + ": ";
    switch (r.rc) {
        case 6: return where + "unknown server name";
        case 7: return where + "no connection (server not reachable or port closed)";
        case 9:
        case 67: return where + "login failed (user name or password wrong)";
        case 28: return where + "no answer (timeout)";
        case 35:
        case 60: return where + "secure connection failed (certificate not trusted?)";
        case 78: return where + "file not found: " + name_;
        default: break;
    }
    if (r.code == 401 || r.code == 403) return where + "access denied (HTTP " + std::to_string(r.code) + ")";
    if (r.code == 404) return where + "file not found (HTTP 404): " + name_;
    if (r.code >= 400) return where + "HTTP " + std::to_string(r.code);
    std::string m = r.message;
    if (m.rfind("curl: (", 0) == 0) {
        const size_t p = m.find(") ");
        if (p != std::string::npos) m = m.substr(p + 2);
    }
    return where + (m.empty() ? "transfer failed (curl " + std::to_string(r.rc) + ")" : m);
}

int Source::run_sftp(const std::string& command, std::string& errors,
                     const std::function<bool(const char*, size_t)>& out) {
    platform::ProcessSpec spec;
    // BatchMode=no has to come before -b, ssh takes the first value. otherwise no
    // password prompts. INFO: see ssh.cpp
    spec.args = {program_.u8string(), "-oLogLevel=INFO", "-oBatchMode=no", "-oStrictHostKeyChecking=accept-new",
                 "-oNumberOfPasswordPrompts=1", "-oConnectTimeout=20", "-oServerAliveInterval=15", "-b", "-"};
    if (!port_.empty()) {
        spec.args.push_back("-P");
        spec.args.push_back(port_);
    }
    if (!user_.empty()) spec.args.push_back("-oUser=" + user_);
    spec.args.push_back("--");
    spec.args.push_back(host_);
    spec.input = command + "\n";
    const std::string self = platform::self_path().u8string();
    spec.env = {{"SSH_ASKPASS", self}, {"SSH_ASKPASS_REQUIRE", "force"}, {"FASTLOG_ASKPASS", "1"}};
    if (!password_.empty()) spec.env.push_back({"FASTLOG_ASKPASS_SECRET", password_});
    if (!std::getenv("DISPLAY")) spec.env.push_back({"DISPLAY", ":0"}); // older ssh only uses askpass with DISPLAY set
    if (out) return platform::run_process(spec, out, errors, &cancel_);
    return platform::run_process(spec, [](const char*, size_t) { return true; }, errors, &cancel_);
}

// iterative, the recursive one was exponential on *a*a*a*b
bool wildcard(const char* p, const char* s) {
    const char* star = nullptr;
    const char* resume = nullptr;
    while (*s) {
        if (*p == '*') {
            star = p++;
            resume = s;
        } else if (*p && (*p == '?' || *p == *s)) {
            ++p;
            ++s;
        } else if (star) {
            p = star + 1;
            s = ++resume;
        } else {
            return false;
        }
    }
    while (*p == '*') ++p;
    return !*p;
}

// ls -l style plus the DOS style IIS FTP sends. files and links only
std::vector<std::string> listed_files(const std::string& text) {
    std::vector<std::string> out;
    for (std::string l : lines_of(text)) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (l.empty()) continue;
        std::vector<std::pair<size_t, size_t>> f;
        size_t i = 0;
        const bool dos = std::isdigit(static_cast<unsigned char>(l[0])) != 0;
        const size_t before_name = dos ? 3 : 8;
        while (i < l.size() && f.size() < before_name) {
            while (i < l.size() && l[i] == ' ') ++i;
            const size_t b = i;
            while (i < l.size() && l[i] != ' ') ++i;
            if (i > b) f.push_back({b, i});
        }
        while (i < l.size() && l[i] == ' ') ++i;
        if (f.size() < before_name || i >= l.size()) continue;
        std::string name = l.substr(i);
        if (dos) {
            if (l.compare(f[2].first, 5, "<DIR>") == 0) continue;
        } else {
            const char type = l[0];
            if (type != '-' && type != 'l') continue;
            if (type == 'l') name.resize(std::min(name.size(), name.find(" -> ")));
        }
        name = name.substr(name.rfind('/') + 1); // sftp lists "dir/name"
        if (name.empty() || name[0] == '.') continue;
        out.push_back(name);
    }
    return out;
}

namespace {

std::string percent_encode(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            o += static_cast<char>(c);
        } else {
            o += '%';
            o += hex[c >> 4];
            o += hex[c & 15];
        }
    }
    return o;
}

} // namespace

std::vector<std::string> Source::list(std::string& error) {
    std::lock_guard<std::mutex> lock(transfer_mu_);
    std::string text;
    auto sink = [&](const char* p, size_t n) {
        if (text.size() < (16u << 20)) text.append(p, n);
        return true;
    };
    if (kind_ == Kind::Sftp) {
        std::string errors;
        // @ = no echo
        if (run_sftp("@ls -l " + sftp_quote(remote_path_), errors, sink) != 0) {
            error = sftp_error(errors);
            if (contains(errors, "not found")) error = host_ + ": folder not found: " + remote_path_;
            return {};
        }
    } else {
        const std::string file_url = url_;
        url_ = dir_url_;
        const CurlResult r = run_curl("", sink);
        url_ = file_url;
        if (r.rc != 0) {
            error = curl_error(r);
            if (r.rc == 9 || r.rc == 78) error = host_ + ": folder not found or no access: " + dir_url_;
            return {};
        }
    }
    const std::string pattern = name_.empty() ? "*" : name_;
    std::vector<std::string> names;
    for (const std::string& n : listed_files(text)) {
        if (wildcard(pattern.c_str(), n.c_str())) names.push_back(n);
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    if (names.empty()) error = host_ + ": no files match " + (name_.empty() ? dir_url_ : dir_url_ + name_);
    return names;
}

std::shared_ptr<Source> Source::open_entry(const std::string& name, std::string& error) const {
    auto s = open(dir_url_ + percent_encode(name), error);
    if (!s) return nullptr;
    s->set_user(user_);
    s->set_password(password_);
    return s;
}

std::string Source::sftp_error(const std::string& errors) const {
    const std::string where = host_ + ": ";
    if (contains(errors, "Permission denied")) return where + "login failed (user name, password or key wrong)";
    if (contains(errors, "Could not resolve hostname")) return where + "unknown server name";
    if (contains(errors, "IDENTIFICATION HAS CHANGED") || contains(errors, "Host key verification failed")) {
        return where + "the server's host key changed or isn't trusted; check it with ssh first";
    }
    if (contains(errors, "not found")) return where + "file not found: " + remote_path_;
    if (contains(errors, "Connection refused")) return where + "connection refused (no SSH server on that port?)";
    if (contains(errors, "timed out")) return where + "no answer (timeout)";
    if (contains(errors, "Connection closed by") || contains(errors, "Connection reset") ||
        contains(errors, "kex_exchange_identification")) {
        return where + "the server closed the connection (overloaded, or this address is blocked?); try again";
    }
    for (const std::string& l : lines_of(errors)) {
        if (l != "Connection closed" && l.rfind("sftp>", 0) != 0) return where + l;
    }
    if (cancel_) return where + "stopped";
    if (contains(errors, "Connection closed")) return where + "login failed or connection closed by the server";
    return where + "transfer failed";
}

uint64_t Source::remote_size() {
    std::string text;
    auto sink = [&](const char* p, size_t n) {
        if (text.size() < 65536) text.append(p, n);
        return true;
    };
    uint64_t size = UINT64_MAX;
    if (kind_ == Kind::Sftp) {
        std::string errors;
        if (run_sftp("@ls -ln " + sftp_quote(remote_path_), errors, sink) != 0) return UINT64_MAX;
        for (const std::string& l : lines_of(text)) {
            if (l.empty() || l[0] != '-') continue;
            size_t i = 0, field = 0;
            while (i < l.size() && field < 4) {
                while (i < l.size() && l[i] != ' ') ++i;
                while (i < l.size() && l[i] == ' ') ++i;
                ++field;
            }
            if (i < l.size() && std::isdigit(static_cast<unsigned char>(l[i]))) size = std::strtoull(l.c_str() + i, nullptr, 10);
            break;
        }
        return size;
    }
    // Content-Length (FTP reports SIZE that way too)
    if (run_curl("head\n", sink).rc != 0) return UINT64_MAX;
    for (const std::string& l : lines_of(text)) {
        if (l.size() > 15 && (l.compare(0, 15, "Content-Length:") == 0 || l.compare(0, 15, "content-length:") == 0)) {
            size = std::strtoull(l.c_str() + 15, nullptr, 10); // last one wins (redirects)
        }
    }
    return size;
}

bool Source::room_for(uint64_t need, std::string& error) const {
    const uint64_t free = platform::free_space(local_.parent_path());
    if (free == UINT64_MAX || (free > kMinFreeBytes && free - kMinFreeBytes >= need)) return true;
    error = host_ + ": " + name_ + " is " + size_text(need) + ", but only " + size_text(free) +
            " are free here (" + size_text(kMinFreeBytes) +
            " stays free).";
    if (kind_ == Kind::Sftp) {
        const std::string path = remote_path_.empty() || remote_path_[0] != '/' ? "/~/" + remote_path_ : remote_path_;
        error += " Analyze it on the server instead: ssh://" + (user_.empty() ? "" : user_ + "@") + host_ +
                 (port_.empty() ? "" : ":" + port_) + path;
    }
    return false;
}

bool Source::low_space(uint64_t extra) const {
    return platform::free_space(local_.parent_path()) < kMinFreeBytes + extra;
}

std::string Source::full_message() const {
    return host_ + ": stopped copying " + name_ + ": this computer's disk is almost full (" +
           size_text(kMinFreeBytes) + " stays free)";
}

// sftp writes the file itself, so watch the disk from the side
int Source::sftp_transfer(const std::string& command, std::string& errors, bool& disk_full,
                          const std::function<void(uint64_t)>& progress) {
    std::atomic<bool> done{false}, full{false};
    std::thread ticker([&] {
        for (int k = 0; !done; ++k) {
            if (progress) progress(file_size_or_0(local_));
            if (k % 2 == 0 && low_space()) {
                full = true;
                cancel_ = true;
            }
            for (int i = 0; i < 5 && !done; ++i) platform::sleep_ms(50);
        }
    });
    const int rc = run_sftp(command, errors);
    done = true;
    ticker.join();
    disk_full = full;
    if (full) cancel_ = false;
    return rc;
}

bool Source::full_copy(std::string& error, const std::function<void(uint64_t)>& progress) {
    const uint64_t expected = remote_size();
    if (expected != UINT64_MAX && !room_for(expected, error)) return false;
    bool disk_full = false;
    auto full_error = [&] {
        error = full_message();
        return false;
    };
    if (kind_ == Kind::Sftp) {
        // windows sftp can't write a file that's open for reading -> first copy goes
        // straight to temp, later ones to a side file that gets copied over
        const bool direct = !fetched_;
        const std::filesystem::path target = direct ? local_ : new_temp_file(".part");
        std::string errors;
        const int rc = sftp_transfer("get " + sftp_quote(remote_path_) + " " + sftp_quote(slashed(target)), errors,
                                     disk_full, progress);
        bool ok = rc == 0;
        if (disk_full) {
            if (!direct) remove_temp_file(target);
            return full_error();
        }
        if (!ok) error = sftp_error(errors);
        if (!direct) {
            if (ok) {
                platform::OutputFile out;
                uint64_t written = 0;
                ok = out.create(platform::native_path(local_)) && copy_from(target, 0, out, written) && out.close();
                if (!ok) error = "can't write a temporary file: " + out.describe_error();
            }
            remove_temp_file(target);
        }
        size_ = file_size_or_0(local_);
        return ok;
    }
    platform::OutputFile out;
    if (!out.create(platform::native_path(local_))) {
        error = "can't write a temporary file: " + out.describe_error();
        return false;
    }
    size_ = 0;
    uint64_t got = 0;
    auto last = std::chrono::steady_clock::now();
    bool write_failed = false;
    const CurlResult r = run_curl("", [&](const char* p, size_t n) {
        if ((got >> 26) != ((got + n) >> 26) && low_space(64u << 20)) {
            disk_full = true;
            return false;
        }
        if (!out.write(p, n)) {
            write_failed = true;
            return false;
        }
        got += n;
        size_ = got;
        if (progress && std::chrono::steady_clock::now() - last > std::chrono::milliseconds(250)) {
            last = std::chrono::steady_clock::now();
            progress(got);
        }
        return true;
    });
    out.close();
    if (disk_full) return full_error();
    if (write_failed) {
        error = "can't write a temporary file: " + out.describe_error();
        return false;
    }
    if (r.rc != 0) {
        error = curl_error(r);
        return false;
    }
    return true;
}

std::vector<std::shared_ptr<Source>> Source::parts() const {
    std::lock_guard<std::mutex> lock(parts_mu_);
    return parts_;
}

bool Source::expand(std::string& error) {
    if (!parts().empty()) return true;
    const std::vector<std::string> names = list(error);
    if (names.empty()) return false;
    std::vector<std::shared_ptr<Source>> got;
    for (const std::string& n : names) {
        auto p = open_entry(n, error);
        if (!p) return false;
        got.push_back(std::move(p));
    }
    std::lock_guard<std::mutex> lock(parts_mu_);
    parts_ = std::move(got);
    return true;
}

bool Source::fetch(std::string& error, const std::function<void(uint64_t)>& progress, unsigned idle_ms) {
    if (listing_) {
        if (!expand(error)) return false;
        uint64_t done = 0;
        std::string first_error;
        for (const auto& p : parts()) {
            if (cancel_) break;
            std::string e;
            if (!p->fetched()) {
                std::function<void(uint64_t)> part_progress;
                if (progress) part_progress = [&](uint64_t n) { progress(done + n); };
                if (!p->fetch(e, part_progress) && first_error.empty()) first_error = e;
            }
            if (p->fetched()) fetched_ = true;
            done += p->size();
        }
        error = first_error;
        return first_error.empty() && !cancel_;
    }
    if (kind_ == Kind::Stdin) {
        const bool ok = wait_stdin(error, progress, idle_ms);
        fetched_ = true;
        return ok;
    }
    std::lock_guard<std::mutex> lock(transfer_mu_);
    const bool ok = full_copy(error, progress);
    if (ok) fetched_ = true;
    return ok;
}

Source::Change Source::update(std::string& error) {
    if (listing_) {
        if (!expand(error)) return Change::Failed;
        Change result = Change::None;
        size_t failed = 0;
        const auto ps = parts();
        for (const auto& p : ps) {
            if (cancel_) return Change::Failed;
            std::string e;
            const Change c = p->update(e);
            if (c == Change::Failed) {
                ++failed;
                if (error.empty()) error = e;
            } else if (c == Change::Replaced || (c == Change::Grew && result != Change::Replaced)) {
                result = c;
            }
            if (p->fetched()) fetched_ = true;
        }
        return failed == ps.size() ? Change::Failed : result;
    }
    if (kind_ == Kind::Stdin) return Change::None;
    std::lock_guard<std::mutex> lock(transfer_mu_);
    if (!fetched_) {
        if (!full_copy(error, {})) return Change::Failed;
        fetched_ = true;
        return size_ ? Change::Grew : Change::None;
    }
    const uint64_t have = kind_ == Kind::Sftp ? file_size_or_0(local_) : size_.load();
    if (have == 0) {
        if (!full_copy(error, {})) return Change::Failed;
        return size_ ? Change::Grew : Change::None;
    }
    // after running out of space: don't download the same stuff again every 2 seconds
    // just to throw it away
    if (low_space(space_needed_)) {
        error = full_message();
        return Change::Failed;
    }
    space_needed_ = 0;
    bool disk_full = false;
    auto out_of_space = [&](const std::filesystem::path& part) {
        space_needed_ = std::max<uint64_t>(2 * file_size_or_0(part), 64u << 20);
        remove_temp_file(part);
        error = full_message();
        return Change::Failed;
    };

    if (kind_ == Kind::Sftp) {
        // reget only looks at the local size. so: sparse placeholder kOverlap bytes
        // shorter than the copy, the overlap has to match or it's a different file.
        // refuses if the remote got shorter. yes this is a hack
        const uint64_t k = std::min(have, kOverlap);
        const uint64_t start = have - k;
        const std::string tail = read_part(local_, start, static_cast<size_t>(k));
        const std::filesystem::path part = new_temp_file(".part");
        if (tail.size() != k || !platform::create_sparse_file(platform::native_path(part), start)) {
            error = "can't write a temporary file";
            remove_temp_file(part);
            return Change::Failed;
        }
        std::string errors;
        const int rc = sftp_transfer("reget " + sftp_quote(remote_path_) + " " + sftp_quote(slashed(part)), errors,
                                     disk_full, {});
        const uint64_t part_size = file_size_or_0(part);
        // it's in there twice for a moment: part + appended to the copy
        if (disk_full || (rc == 0 && part_size > have && low_space(part_size - have))) {
            space_needed_ = std::max<uint64_t>(2 * (part_size > start ? part_size - start : 0), 64u << 20);
            remove_temp_file(part);
            error = full_message();
            return Change::Failed;
        }
        Change result = Change::Failed;
        if (rc != 0) {
            if (contains(errors, "larger than remote") || contains(errors, "smaller than local")) {
                result = full_copy(error, {}) ? Change::Replaced : Change::Failed;
            } else {
                error = sftp_error(errors);
            }
        } else if (part_size < have || read_part(part, start, static_cast<size_t>(k)) != tail) {
            result = full_copy(error, {}) ? Change::Replaced : Change::Failed;
        } else {
            platform::OutputFile app;
            uint64_t added = 0;
            if (!app.append(platform::native_path(local_)) || !copy_from(part, have, app, added) || !app.close()) {
                error = "can't write a temporary file: " + app.describe_error();
            } else {
                size_ = have + added;
                result = added ? Change::Grew : Change::None;
            }
        }
        remove_temp_file(part);
        return result;
    }

    // re-request the last kOverlap bytes + the rest, mismatch = replaced, copy again
    const uint64_t k = std::min(have, kOverlap);
    const uint64_t start = have - k;
    const std::string tail = read_part(local_, start, static_cast<size_t>(k));
    if (tail.size() != k) {
        if (!full_copy(error, {})) return Change::Failed;
        return Change::Replaced;
    }
    const std::filesystem::path part = new_temp_file(".part");
    platform::OutputFile out;
    if (!out.create(platform::native_path(part))) {
        error = "can't write a temporary file: " + out.describe_error();
        remove_temp_file(part);
        return Change::Failed;
    }
    bool write_failed = false;
    uint64_t got = 0;
    const CurlResult r = run_curl("range = \"" + std::to_string(start) + "-\"\n", [&](const char* p, size_t n) {
        if ((got >> 26) != ((got + n) >> 26) && low_space(64u << 20)) {
            disk_full = true;
            return false;
        }
        got += n;
        if (!out.write(p, n)) write_failed = true;
        return !write_failed;
    });
    out.close();
    if (disk_full) return out_of_space(part);
    const bool http = scheme_ == "http" || scheme_ == "https";
    Change result = Change::Failed;
    if (write_failed) {
        error = "can't write a temporary file";
    } else if ((http && r.code == 416) || (!http && r.rc == 36)) {
        result = full_copy(error, {}) ? Change::Replaced : Change::Failed;
    } else if (r.rc != 0) {
        error = curl_error(r);
    } else {
        const uint64_t body = file_size_or_0(part);
        // 200 = server ignored the range and sent everything
        const uint64_t at = http && r.code == 200 ? start : 0;
        if (body >= at + k && read_part(part, at, static_cast<size_t>(k)) == tail) {
            if (low_space(body - at - k)) return out_of_space(part);
            platform::OutputFile app;
            uint64_t added = 0;
            if (!app.append(platform::native_path(local_)) || !copy_from(part, at + k, app, added) || !app.close()) {
                error = "can't write a temporary file: " + app.describe_error();
            } else {
                size_ = have + added;
                result = added ? Change::Grew : Change::None;
            }
        } else {
            result = full_copy(error, {}) ? Change::Replaced : Change::Failed;
        }
    }
    remove_temp_file(part);
    return result;
}

void Source::start_live(unsigned interval_ms) {
    if (kind_ == Kind::Stdin) {
        start_stdin();
        return;
    }
    if (pump_.joinable()) return;
    cancel_ = false;
    {
        std::lock_guard<std::mutex> lock(pump_mu_);
        pump_stop_ = false;
    }
    pump_ = std::thread([this, interval_ms] {
        std::unique_lock<std::mutex> lock(pump_mu_);
        for (;;) {
            pump_cv_.wait_for(lock, std::chrono::milliseconds(interval_ms), [&] { return pump_stop_; });
            if (pump_stop_) return;
            lock.unlock();
            std::string err;
            update(err);
            {
                std::lock_guard<std::mutex> el(error_mu_);
                last_error_ = err;
            }
            lock.lock();
        }
    });
}

void Source::stop_live() {
    if (!pump_.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(pump_mu_);
        pump_stop_ = true;
    }
    cancel_ = true;
    const auto ps = parts();
    for (const auto& p : ps) p->cancel_ = true;
    pump_cv_.notify_all();
    pump_.join();
    cancel_ = false;
    for (const auto& p : ps) p->cancel_ = false;
    std::lock_guard<std::mutex> el(error_mu_);
    last_error_.clear();
}

bool askpass_requested() {
    const char* v = std::getenv("FASTLOG_ASKPASS");
    return v && *v;
}

int askpass_main(const std::vector<std::string>& args, bool terminal) {
    const std::string prompt = args.empty() ? std::string("Password: ") : args[0];
    // never answer yes/no questions (host keys)
    if (contains(prompt, "yes/no") || contains(prompt, "fingerprint")) return 1;
    if (!contains(prompt, "password") && !contains(prompt, "passphrase") && !contains(prompt, "pin")) return 1;
    const char* secret = std::getenv("FASTLOG_ASKPASS_SECRET");
    std::string answer;
    if (secret && *secret) {
        answer = secret;
    } else if (!terminal || !platform::read_password(prompt, answer)) {
        return 1;
    }
    platform::write_stdout(answer + "\n");
    return 0;
}

} // namespace fastlog::io
