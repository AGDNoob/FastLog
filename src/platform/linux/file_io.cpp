// pread into per-thread buffers. numbers (WSL2, 5600X, 1.47 GB cached, 12 threads):
//   pread 128K..1M  ~35.5 GB/s
//   pread 4M        ~15 GB/s
//   mmap            ~14 GB/s
//   mmap+POPULATE   ~6 GB/s

#include "../platform.hpp"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fastlog::platform {

const size_t kReadBlockBytes = 1 << 20;

bool InputFile::open(const std::filesystem::path& path) {
    close();
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        error_ = static_cast<unsigned long>(errno);
        return false;
    }
    native_ = fd;
    struct stat st;
    if (fstat(fd, &st) < 0) {
        error_ = static_cast<unsigned long>(errno);
        close();
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        error_ = EISDIR;
        close();
        return false;
    }
    size_ = static_cast<uint64_t>(st.st_size);
    // bigger readahead, helps when it's not cached yet
    posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
    return true;
}

size_t InputFile::read_at(uint64_t offset, char* buf, size_t len) noexcept {
    size_t done = 0;
    while (done < len) {
        const ssize_t got = ::pread(static_cast<int>(native_), buf + done, len - done,
                                    static_cast<off_t>(offset + done));
        if (got < 0) {
            if (errno == EINTR) continue;
            error_ = static_cast<unsigned long>(errno);
            break;
        }
        if (got == 0) break;
        done += static_cast<size_t>(got);
    }
    return done;
}

std::string InputFile::describe_error() const {
    return std::strerror(static_cast<int>(error_));
}

void InputFile::close() noexcept {
    if (native_ >= 0) {
        ::close(static_cast<int>(native_));
        native_ = -1;
    }
}

uint64_t InputFile::refresh_size() noexcept {
    struct stat st;
    if (native_ >= 0 && fstat(static_cast<int>(native_), &st) == 0) size_ = static_cast<uint64_t>(st.st_size);
    return size_;
}

std::pair<uint64_t, uint64_t> InputFile::identity() const noexcept {
    struct stat st;
    if (native_ < 0 || fstat(static_cast<int>(native_), &st) != 0) return {0, 0};
    return {static_cast<uint64_t>(st.st_dev) + 1, static_cast<uint64_t>(st.st_ino)};
}

std::filesystem::path InputFile::current_path() const {
    if (native_ < 0) return {};
    return std::filesystem::path("/proc/self/fd") / std::to_string(native_);
}

bool create_sparse_file(const std::filesystem::path& path, uint64_t size) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    const bool ok = ::ftruncate(fd, static_cast<off_t>(size)) == 0;
    ::close(fd);
    return ok;
}

bool OutputFile::append(const std::filesystem::path& path) {
    close();
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) {
        error_ = static_cast<unsigned long>(errno);
        return false;
    }
    native_ = fd;
    error_ = 0;
    return true;
}

bool OutputFile::create(const std::filesystem::path& path) {
    close();
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        error_ = static_cast<unsigned long>(errno);
        return false;
    }
    native_ = fd;
    error_ = 0;
    return true;
}

bool OutputFile::write(const char* p, size_t n) noexcept {
    while (n) {
        const ssize_t w = ::write(static_cast<int>(native_), p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            error_ = static_cast<unsigned long>(errno);
            return false;
        }
        p += w;
        n -= static_cast<size_t>(w);
    }
    return true;
}

bool OutputFile::close() noexcept {
    if (native_ >= 0) {
        if (::close(static_cast<int>(native_)) != 0 && error_ == 0) error_ = static_cast<unsigned long>(errno);
        native_ = -1;
    }
    return error_ == 0;
}

std::string OutputFile::describe_error() const { return std::strerror(static_cast<int>(error_)); }

namespace {

std::atomic<bool> g_have_temp_folder{false};

const std::string& temp_folder() {
    static const std::string* folder = [] { // never destroyed: used from atexit
        const char* dir = std::getenv("TMPDIR");
        std::string t = std::string(dir && *dir ? dir : "/tmp") + "/fastlog-XXXXXX";
        if (::mkdtemp(t.data())) g_have_temp_folder = true;
        else t = "/nonexistent"; // creating files fails with a proper message then
        return new std::string(t);
    }();
    return *folder;
}

} // namespace

std::filesystem::path make_temp_path(const std::string& suffix) {
    static std::atomic<unsigned> counter{0};
    return std::filesystem::path(temp_folder()) / (std::to_string(++counter) + suffix);
}

void remove_temp_folder() {
    if (g_have_temp_folder) ::rmdir(temp_folder().c_str());
}

void sleep_ms(unsigned ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = static_cast<long>(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

} // namespace fastlog::platform
