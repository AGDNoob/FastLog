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
#include <winioctl.h>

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

uint64_t InputFile::refresh_size() noexcept {
    LARGE_INTEGER sz;
    if (native_ != -1 && GetFileSizeEx(as_handle(native_), &sz)) size_ = static_cast<uint64_t>(sz.QuadPart);
    return size_;
}

std::pair<uint64_t, uint64_t> InputFile::identity() const noexcept {
    BY_HANDLE_FILE_INFORMATION info;
    if (native_ == -1 || !GetFileInformationByHandle(as_handle(native_), &info)) return {0, 0};
    return {info.dwVolumeSerialNumber + 1ull, (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
}

std::filesystem::path InputFile::current_path() const {
    if (native_ == -1) return {};
    std::wstring buf(512, L'\0');
    for (int tries = 0; tries < 2; ++tries) {
        const DWORD n = GetFinalPathNameByHandleW(as_handle(native_), buf.data(), static_cast<DWORD>(buf.size()),
                                                  FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (n == 0) return {};
        if (n < buf.size()) {
            buf.resize(n);
            return std::filesystem::path(buf);
        }
        buf.assign(n + 1, L'\0');
    }
    return {};
}

namespace {
std::string win32_message(unsigned long e) {
    char buf[256];
    const DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                   static_cast<DWORD>(e), 0, buf, sizeof(buf), nullptr);
    if (n == 0) return "Win32 error " + std::to_string(e);
    std::string msg(buf, n);
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r' || msg.back() == ' ')) msg.pop_back();
    return msg;
}
} // namespace

bool OutputFile::create(const std::filesystem::path& path) {
    close();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        error_ = GetLastError();
        return false;
    }
    native_ = reinterpret_cast<intptr_t>(h);
    error_ = 0;
    return true;
}

bool create_sparse_file(const std::filesystem::path& path, uint64_t size) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &n, nullptr); // without it: zeros written later
    LARGE_INTEGER pos;
    pos.QuadPart = static_cast<LONGLONG>(size);
    const bool ok = SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) && SetEndOfFile(h);
    CloseHandle(h);
    return ok;
}

bool OutputFile::append(const std::filesystem::path& path) {
    close();
    // Others may read it meanwhile (the analysis of a file being downloaded).
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        error_ = GetLastError();
        return false;
    }
    native_ = reinterpret_cast<intptr_t>(h);
    error_ = 0;
    return true;
}

bool OutputFile::write(const char* p, size_t n) noexcept {
    while (n) {
        const DWORD want = static_cast<DWORD>(n > (1u << 30) ? (1u << 30) : n);
        DWORD done = 0;
        if (!WriteFile(as_handle(native_), p, want, &done, nullptr) || done == 0) {
            error_ = GetLastError();
            return false;
        }
        p += done;
        n -= done;
    }
    return true;
}

bool OutputFile::close() noexcept {
    if (native_ != -1) {
        CloseHandle(as_handle(native_));
        native_ = -1;
    }
    return error_ == 0;
}

std::string OutputFile::describe_error() const { return win32_message(error_); }

std::filesystem::path make_temp_path(const std::string& suffix) {
    static LONG counter = 0;
    wchar_t dir[MAX_PATH + 1];
    const DWORD n = GetTempPathW(MAX_PATH + 1, dir);
    std::filesystem::path base = n ? std::filesystem::path(std::wstring(dir, n)) : std::filesystem::temp_directory_path();
    const std::string name = "fastlog-" + std::to_string(GetCurrentProcessId()) + "-" +
                             std::to_string(InterlockedIncrement(&counter)) + suffix;
    return base / std::filesystem::u8path(name);
}

void sleep_ms(unsigned ms) { Sleep(ms); }

} // namespace fastlog::platform
