// Linux file reading: pread into per-thread buffers (see read_buffer.hpp).
//
// Measured (WSL2, kernel 6.6, Ryzen 5 5600X, DDR4-3200 dual channel, 1.47 GB
// log in the page cache, AVX2 kernel, 12 threads):
//   pread 128 KiB..1 MiB blocks   ~35.5 GB/s   (RAM read limit ~43 GB/s)
//   pread 4 MiB blocks            ~15 GB/s     (buffers no longer cache resident)
//   mmap (+MADV_SEQUENTIAL)       ~14 GB/s     (page faults, even with fault-around)
//   mmap + MAP_POPULATE           ~6 GB/s      (single-threaded populate up front)
// So pread with 1 MiB blocks, same as on Windows.

#include "../platform.hpp"

#include <cerrno>
#include <cstring>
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
    // Doubles the kernel's readahead window for this file -- matters when
    // the file is not cached yet.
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

} // namespace fastlog::platform
