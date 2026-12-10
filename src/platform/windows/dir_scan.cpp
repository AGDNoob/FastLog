// FindFirstFileExW: way faster than std::filesystem with thousands of files
// (FindExInfoBasic, LARGE_FETCH, size comes with the entry)

#include "../platform.hpp"
#include "../../analyzer.hpp"

#ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace fastlog::platform {

std::string wide_to_utf8(const wchar_t* w, size_t n); // system.cpp

namespace {

void scan(const std::wstring& dir_path, const std::wstring& rel, bool recursive, const std::string& prefix,
          std::vector<InputEntry>& out) {
    std::wstring base = dir_path;
    if (!base.empty() && base.back() != L'\\') base += L'\\';

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((base + L'*').c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return; // skip, not fatal

    do {
        const wchar_t* name = fd.cFileName;
        if (name[0] == L'.' && (name[1] == L'\0' || (name[1] == L'.' && name[2] == L'\0'))) continue;

        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            // never follow junctions/symlinks, they can loop forever
            if (recursive && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                scan(base + name, rel + name + L'\\', true, prefix, out);
            }
            continue;
        }
        // by NAME only so "C:\v1.0\LICENSE" doesn't count as a .0 file
        if (!is_text_file_name(wide_to_utf8(name, wcslen(name)))) continue;

        const uint64_t size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        const std::wstring rel_name = rel + name;
        out.push_back({std::filesystem::path(base + name), size,
                       prefix + wide_to_utf8(rel_name.data(), rel_name.size())});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

} // namespace

std::vector<InputEntry> list_directory(const std::filesystem::path& dir, bool recursive,
                                       const std::string& display_prefix) {
    std::vector<InputEntry> files;
    files.reserve(1024);
    scan(native_path(dir).native(), std::wstring(), recursive, display_prefix, files);
    return files;
}

} // namespace fastlog::platform
