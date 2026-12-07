// Windows file reading.
//
// Why positional ReadFile instead of a memory mapping: measured on a
// Ryzen 5 5600X / DDR4-3200 dual channel with a 1.47 GB log in the file
// cache, MapViewOfFile + the AVX2 kernel ran at ~8 GB/s, ReadFile into
// per-thread 1 MiB buffers at ~17-20 GB/s. Every 4 KiB page of a mapping
// costs a soft page fault on first touch (~385k for that file), and they
// serialize on the memory manager's locks across threads; ReadFile is one
// kernel copy per block. 256 KiB..1 MiB blocks measured the same, 4 MiB
// was slower (no longer cache resident).

#include "../platform.hpp"

#ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace fastlog::platform {

const size_t kReadBlockBytes = 1 << 20;

namespace {
HANDLE as_handle(intptr_t h) { return reinterpret_cast<HANDLE>(h); }
}

bool InputFile::open(const std::filesystem::path& path) {
    close();
    // Share WRITE and DELETE too, so files another process is still
    // appending to (active logs) or rotating can be read.
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        error_ = GetLastError();
        return false;
    }
    native_ = reinterpret_cast<intptr_t>(h);
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz)) {
        error_ = GetLastError();
        close();
        return false;
    }
    size_ = static_cast<uint64_t>(sz.QuadPart);
    return true;
}

size_t InputFile::read_at(uint64_t offset, char* buf, size_t len) noexcept {
    size_t done = 0;
    while (done < len) {
        OVERLAPPED ov{};
        const uint64_t off = offset + done;
        ov.Offset = static_cast<DWORD>(off);
        ov.OffsetHigh = static_cast<DWORD>(off >> 32);
        const DWORD want = static_cast<DWORD>(len - done > (1u << 30) ? (1u << 30) : len - done);
        DWORD got = 0;
        if (!ReadFile(as_handle(native_), buf + done, want, &got, &ov)) {
            const DWORD e = GetLastError();
            if (e != ERROR_HANDLE_EOF) error_ = e;
            break;
        }
        if (got == 0) break;
        done += got;
    }
    return done;
}

std::string InputFile::describe_error() const {
    char buf[256];
    const DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                   static_cast<DWORD>(error_), 0, buf, sizeof(buf), nullptr);
    if (n == 0) return "Win32 error " + std::to_string(error_);
    std::string msg(buf, n);
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r' || msg.back() == ' ')) msg.pop_back();
    return msg;
}

void InputFile::close() noexcept {
    if (native_ != -1) {
        CloseHandle(as_handle(native_));
        native_ = -1;
    }
}

} // namespace fastlog::platform
