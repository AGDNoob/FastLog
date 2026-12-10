
#include "../platform.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <mutex>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <thread>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

extern char** environ;

namespace fastlog::platform {

namespace {

volatile std::sig_atomic_t g_interrupted = 0;

void on_signal(int) {
    g_interrupted = 1;
}

void close_fd(int& fd) {
    if (fd >= 0) ::close(fd);
    fd = -1;
}

} // namespace

int run_process(const ProcessSpec& spec, const std::function<bool(const char*, size_t)>& on_output,
                std::string& errors, const std::atomic<bool>* cancel) {
    errors.clear();
    if (spec.args.empty()) {
        errors = "no program given";
        return -1;
    }
    // socketpair so a dead child gives EPIPE (MSG_NOSIGNAL) instead of SIGPIPE
    int in_sv[2] = {-1, -1}, out_p[2] = {-1, -1}, err_p[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, in_sv) != 0 || pipe2(out_p, O_CLOEXEC) != 0 ||
        pipe2(err_p, O_CLOEXEC) != 0) {
        errors = std::string("can't create a pipe: ") + std::strerror(errno);
        for (int* fd : {&in_sv[0], &in_sv[1], &out_p[0], &out_p[1], &err_p[0], &err_p[1]}) close_fd(*fd);
        return -1;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in_sv[1], 0);
    posix_spawn_file_actions_adddup2(&fa, out_p[1], 1);
    posix_spawn_file_actions_adddup2(&fa, err_p[1], 2);

    std::vector<std::string> env_store;
    for (char** e = environ; e && *e; ++e) {
        const char* eq = std::strchr(*e, '=');
        const std::string name(*e, eq ? static_cast<size_t>(eq - *e) : std::strlen(*e));
        bool replaced = false;
        for (const auto& kv : spec.env) replaced |= kv.first == name;
        if (!replaced) env_store.emplace_back(*e);
    }
    for (const auto& [k, v] : spec.env) env_store.push_back(k + "=" + v);
    std::vector<char*> envp, argv;
    for (auto& s : env_store) envp.push_back(s.data());
    envp.push_back(nullptr);
    std::vector<std::string> args = spec.args;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    pid_t pid = 0;
    const int rc = posix_spawn(&pid, args[0].c_str(), &fa, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    close_fd(in_sv[1]);
    close_fd(out_p[1]);
    close_fd(err_p[1]);
    if (rc != 0) {
        close_fd(in_sv[0]);
        close_fd(out_p[0]);
        close_fd(err_p[0]);
        errors = "can't start " + spec.args[0] + ": " + std::strerror(rc);
        return -1;
    }

    for (size_t done = 0; done < spec.input.size();) {
        const ssize_t n = ::send(in_sv[0], spec.input.data() + done, spec.input.size() - done, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += static_cast<size_t>(n);
    }
    close_fd(in_sv[0]);

    bool stop = false;
    std::vector<char> buf(64 * 1024);
    int fds[2] = {out_p[0], err_p[0]};
    while (fds[0] >= 0 || fds[1] >= 0) {
        if (!stop && ((cancel && cancel->load()) || interrupted())) {
            stop = true;
            ::kill(pid, SIGTERM);
        }
        pollfd p[2];
        nfds_t np = 0;
        int which[2];
        for (int i = 0; i < 2; ++i) {
            if (fds[i] < 0) continue;
            p[np] = {fds[i], POLLIN, 0};
            which[np++] = i;
        }
        const int r = ::poll(p, np, 100);
        if (r < 0 && errno != EINTR) break;
        if (r <= 0) continue;
        for (nfds_t k = 0; k < np; ++k) {
            if (!(p[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            const int i = which[k];
            const ssize_t n = ::read(fds[i], buf.data(), buf.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                close_fd(fds[i]);
                continue;
            }
            if (i == 0) {
                if (!stop && !on_output(buf.data(), static_cast<size_t>(n))) {
                    stop = true;
                    ::kill(pid, SIGTERM);
                }
            } else {
                errors.append(buf.data(), static_cast<size_t>(n));
                if (errors.size() > 65536) errors.erase(0, errors.size() - 65536);
            }
        }
    }
    close_fd(fds[0]);
    close_fd(fds[1]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (stop) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

struct Process::Impl {
    pid_t pid = -1;
    int in = -1, out = -1, err = -1;
    std::thread err_reader;
    mutable std::mutex mu;
    std::string err_text;
    bool killed = false;
    bool reaped = false;
    int status = 0;
};

Process::Process() : impl_(std::make_unique<Impl>()) {}

Process::~Process() {
    kill();
    wait();
}

bool Process::start(const ProcessSpec& spec, std::string& error, std::function<void(const char*, size_t)> on_stderr) {
    if (spec.args.empty() || impl_->pid > 0) {
        error = "no program given";
        return false;
    }
    int in_sv[2] = {-1, -1}, out_p[2] = {-1, -1}, err_p[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, in_sv) != 0 || pipe2(out_p, O_CLOEXEC) != 0 ||
        pipe2(err_p, O_CLOEXEC) != 0) {
        error = std::string("can't create a pipe: ") + std::strerror(errno);
        for (int* fd : {&in_sv[0], &in_sv[1], &out_p[0], &out_p[1], &err_p[0], &err_p[1]}) close_fd(*fd);
        return false;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in_sv[1], 0);
    posix_spawn_file_actions_adddup2(&fa, out_p[1], 1);
    posix_spawn_file_actions_adddup2(&fa, err_p[1], 2);
    std::vector<std::string> env_store;
    for (char** e = environ; e && *e; ++e) {
        const char* eq = std::strchr(*e, '=');
        const std::string name(*e, eq ? static_cast<size_t>(eq - *e) : std::strlen(*e));
        bool replaced = false;
        for (const auto& kv : spec.env) replaced |= kv.first == name;
        if (!replaced) env_store.emplace_back(*e);
    }
    for (const auto& [k, v] : spec.env) env_store.push_back(k + "=" + v);
    std::vector<char*> envp, argv;
    for (auto& s : env_store) envp.push_back(s.data());
    envp.push_back(nullptr);
    std::vector<std::string> args = spec.args;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, args[0].c_str(), &fa, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    close_fd(in_sv[1]);
    close_fd(out_p[1]);
    close_fd(err_p[1]);
    if (rc != 0) {
        close_fd(in_sv[0]);
        close_fd(out_p[0]);
        close_fd(err_p[0]);
        error = "can't start " + spec.args[0] + ": " + std::strerror(rc);
        return false;
    }
    impl_->pid = pid;
    impl_->in = in_sv[0];
    impl_->out = out_p[0];
    impl_->err = err_p[0];
    Impl* im = impl_.get();
    im->err_reader = std::thread([im, on_stderr] {
        char b[4096];
        for (;;) {
            const ssize_t n = ::read(im->err, b, sizeof(b));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            if (on_stderr) on_stderr(b, static_cast<size_t>(n));
            std::lock_guard<std::mutex> lock(im->mu);
            im->err_text.append(b, static_cast<size_t>(n));
            if (im->err_text.size() > 65536) im->err_text.erase(0, im->err_text.size() - 65536);
        }
    });
    return true;
}

bool Process::write(const char* p, size_t n) {
    while (n) {
        if (impl_->in < 0) return false;
        const ssize_t w = ::send(impl_->in, p, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

void Process::close_input() {
    close_fd(impl_->in);
}

size_t Process::read(char* buf, size_t n) {
    for (;;) {
        if (impl_->out < 0) return 0;
        const ssize_t r = ::read(impl_->out, buf, n);
        if (r < 0 && errno == EINTR) continue;
        return r > 0 ? static_cast<size_t>(r) : 0;
    }
}

void Process::kill() {
    if (impl_->pid <= 0 || impl_->reaped) return;
    if (::waitpid(impl_->pid, &impl_->status, WNOHANG) == 0) {
        impl_->killed = true;
        ::kill(impl_->pid, SIGTERM);
    } else {
        impl_->reaped = true; // already gone
    }
}

int Process::wait() {
    if (impl_->pid <= 0) return -1;
    close_input();
    if (!impl_->reaped) {
        while (::waitpid(impl_->pid, &impl_->status, 0) < 0 && errno == EINTR) {
        }
    }
    impl_->pid = -1;
    if (impl_->err_reader.joinable()) impl_->err_reader.join();
    close_fd(impl_->out);
    close_fd(impl_->err);
    if (impl_->killed) return -1;
    return WIFEXITED(impl_->status) ? WEXITSTATUS(impl_->status) : -1;
}

std::string Process::errors() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->err_text;
}

uint64_t free_space(const std::filesystem::path& path) {
    struct statvfs st{};
    if (::statvfs(path.c_str(), &st) != 0) return UINT64_MAX;
    return static_cast<uint64_t>(st.f_bavail) * st.f_frsize;
}

std::filesystem::path find_program(const std::string& name) {
    const char* path = std::getenv("PATH");
    if (!path) path = "/usr/local/bin:/usr/bin:/bin";
    std::string p(path);
    size_t a = 0;
    while (a <= p.size()) {
        size_t b = p.find(':', a);
        if (b == std::string::npos) b = p.size();
        const std::string dir = p.substr(a, b - a);
        if (!dir.empty() && dir[0] == '/') { // absolute only, never cwd
            const std::string full = dir + "/" + name;
            if (::access(full.c_str(), X_OK) == 0) return full;
        }
        a = b + 1;
    }
    return {};
}

std::filesystem::path self_path() {
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return {};
    return std::string(buf, static_cast<size_t>(n));
}

bool stdin_is_terminal() {
    return ::isatty(STDIN_FILENO) != 0;
}

bool stderr_is_terminal() {
    return ::isatty(STDERR_FILENO) != 0;
}

size_t read_stdin(char* buf, size_t n) {
    for (;;) {
        const ssize_t got = ::read(STDIN_FILENO, buf, n);
        if (got < 0 && errno == EINTR) continue;
        return got > 0 ? static_cast<size_t>(got) : 0;
    }
}

bool read_password(const std::string& prompt, std::string& password) {
    password.clear();
    const int fd = ::open("/dev/tty", O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    termios old{};
    const bool term = tcgetattr(fd, &old) == 0;
    if (term) {
        termios quiet = old;
        quiet.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        quiet.c_lflag |= ICANON;
        tcsetattr(fd, TCSAFLUSH, &quiet);
    }
    if (::write(fd, prompt.data(), prompt.size()) < 0) {
    }
    char c = 0;
    bool ok = true;
    for (;;) {
        const ssize_t n = ::read(fd, &c, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ok = !password.empty();
            break;
        }
        if (c == '\n' || c == '\r') break;
        password += c;
    }
    if (term) tcsetattr(fd, TCSAFLUSH, &old);
    if (::write(fd, "\n", 1) < 0) {
    }
    ::close(fd);
    return ok;
}

void write_stdout(const std::string& s) {
    size_t done = 0;
    while (done < s.size()) {
        const ssize_t n = ::write(STDOUT_FILENO, s.data() + done, s.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        done += static_cast<size_t>(n);
    }
}

void catch_interrupt() {
    struct sigaction sa {};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}

bool interrupted() {
    return g_interrupted != 0;
}

} // namespace fastlog::platform
