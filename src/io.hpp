#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>

#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
#else
    #include <fcntl.h>
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace fastlog {

// Size of the per-thread read buffer. Files are no longer memory-mapped:
// each worker reads its part of a file with positional reads into this
// buffer and scans it while it is still hot in cache.
//
// Why not mmap: measured on a Ryzen 5 5600X / DDR4-3200 dual channel with
// a 1.47 GB log already in the OS file cache, mmap + the AVX2 kernel ran
// at ~8 GB/s, while positional reads into per-thread buffers ran at
// ~19-20 GB/s. Every 4 KiB page of a mapping costs a (soft) page fault on
// first touch -- ~385k of them for that file -- and those serialize on
// the process's memory-manager locks across threads; a read() is one
// kernel copy per block instead. Block sizes from 256 KiB to 1 MiB
// measured the same; 4 MiB was slower (no longer cache resident).
constexpr size_t kReadBlockBytes = 1 << 20;

// Thread-local, reused read buffer: no allocation per file, which matters
// for directory scans with thousands of small files. 64-byte aligned.
//
// Rule for callers: don't hold on to its contents across a
// ThreadPool::parallel_for call -- the calling thread helps run queued
// tasks while it waits, and those tasks use this same buffer.
inline char* thread_read_buffer() {
    struct Deleter { void operator()(char* p) const { ::operator delete[](p, std::align_val_t{64}); } };
    thread_local std::unique_ptr<char[], Deleter> buf(
        static_cast<char*>(::operator new[](kReadBlockBytes, std::align_val_t{64})));
    return buf.get();
}

// Read-only file handle with positional reads (thread-safe on POSIX; on
// Windows a synchronous handle serializes I/O, so parallel readers each
// open their own InputFile).
class InputFile {
public:
    InputFile() = default;
    ~InputFile() { close(); }
    InputFile(const InputFile&) = delete;
    InputFile& operator=(const InputFile&) = delete;

    bool open(const std::filesystem::path& path) {
#ifdef _WIN32
        // Share WRITE and DELETE too, so files another process is
        // still appending to (active logs) or rotating can be read.
        handle_ = CreateFileW(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) { error_ = GetLastError(); return false; }
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(handle_, &sz)) { error_ = GetLastError(); close(); return false; }
        size_ = static_cast<uint64_t>(sz.QuadPart);
#else
        fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd_ < 0) { error_ = static_cast<unsigned long>(errno); return false; }
        struct stat st;
        if (fstat(fd_, &st) < 0) { error_ = static_cast<unsigned long>(errno); close(); return false; }
        size_ = static_cast<uint64_t>(st.st_size);
    #ifdef POSIX_FADV_SEQUENTIAL
        posix_fadvise(fd_, 0, 0, POSIX_FADV_SEQUENTIAL);
    #endif
#endif
        return true;
    }

    uint64_t size() const noexcept { return size_; }

    // Reads up to `len` bytes at `offset`. Returns the number of bytes
    // read; fewer than `len` only at end of file (the file shrank) or on
    // error (error() then is non-zero). Unlike a mapping, a file that is
    // truncated while we read it just ends early instead of crashing the
    // process with SIGBUS / an in-page exception.
    size_t read_at(uint64_t offset, char* buf, size_t len) noexcept {
        size_t done = 0;
        while (done < len) {
#ifdef _WIN32
            OVERLAPPED ov{};
            uint64_t off = offset + done;
            ov.Offset = static_cast<DWORD>(off);
            ov.OffsetHigh = static_cast<DWORD>(off >> 32);
            DWORD want = static_cast<DWORD>(len - done > (1u << 30) ? (1u << 30) : len - done);
            DWORD got = 0;
            if (!ReadFile(handle_, buf + done, want, &got, &ov)) {
                DWORD e = GetLastError();
                if (e != ERROR_HANDLE_EOF) error_ = e;
                break;
            }
#else
            ssize_t got = ::pread(fd_, buf + done, len - done, static_cast<off_t>(offset + done));
            if (got < 0) {
                if (errno == EINTR) continue;
                error_ = static_cast<unsigned long>(errno);
                break;
            }
#endif
            if (got == 0) break;
            done += static_cast<size_t>(got);
        }
        return done;
    }

    unsigned long error() const noexcept { return error_; }

    std::string describe_error() const {
#ifdef _WIN32
        char buf[256];
        DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                 static_cast<DWORD>(error_), 0, buf, sizeof(buf), nullptr);
        if (n == 0) return "Win32 error " + std::to_string(error_);
        std::string msg(buf, n);
        while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r' || msg.back() == ' ')) msg.pop_back();
        return msg;
#else
        return std::strerror(static_cast<int>(error_));
#endif
    }

    void close() noexcept {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) { CloseHandle(handle_); handle_ = INVALID_HANDLE_VALUE; }
#else
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
#endif
    }

private:
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
    uint64_t size_ = 0;
    unsigned long error_ = 0;
};

} // namespace fastlog
