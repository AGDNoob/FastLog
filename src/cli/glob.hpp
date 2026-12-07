#pragma once

// File name patterns for --glob: * ? [abc] [a-z] [!a], and ** for any
// number of folders. A pattern without '/' is matched against the file
// name, one with '/' against the path relative to the folder given.

#include <string>
#include <string_view>

namespace fastlog::cli {

inline bool glob_match(std::string_view pat, std::string_view s) {
    constexpr size_t npos = std::string_view::npos;
    size_t p = 0, i = 0;
    size_t star_p = npos, star_i = 0;   // last '*': any characters except '/'
    size_t dstar_p = npos, dstar_i = 0; // last '**': anything, '/' included
    bool dstar_slash = false;           // it was "**/": restart only after a '/'
    while (i < s.size()) {
        if (p < pat.size()) {
            const char c = pat[p];
            if (c == '*') {
                if (p + 1 < pat.size() && pat[p + 1] == '*') {
                    p += 2;
                    dstar_slash = p < pat.size() && pat[p] == '/';
                    if (dstar_slash) ++p;
                    dstar_p = p;
                    dstar_i = i;
                    star_p = npos;
                } else {
                    ++p;
                    star_p = p;
                    star_i = i;
                }
                continue;
            }
            if (c == '?' && s[i] != '/') {
                ++p;
                ++i;
                continue;
            }
            if (c == '[') {
                size_t q = p + 1;
                const bool neg = q < pat.size() && (pat[q] == '!' || pat[q] == '^');
                if (neg) ++q;
                bool hit = false, closed = false;
                for (bool first = true; q < pat.size(); first = false) {
                    if (pat[q] == ']' && !first) {
                        closed = true;
                        break;
                    }
                    char lo = pat[q], hi = lo;
                    if (q + 2 < pat.size() && pat[q + 1] == '-' && pat[q + 2] != ']') {
                        hi = pat[q + 2];
                        q += 3;
                    } else {
                        ++q;
                    }
                    if (s[i] >= lo && s[i] <= hi) hit = true;
                }
                if (closed && hit != neg && s[i] != '/') {
                    p = q + 1;
                    ++i;
                    continue;
                }
                if (!closed && s[i] == '[') { // no closing ']': a literal '['
                    ++p;
                    ++i;
                    continue;
                }
            } else if (c == s[i] && c != '?') {
                ++p;
                ++i;
                continue;
            }
        }
        // Mismatch: let the last '*' take one more character (not a '/'),
        // else the last '**'.
        if (star_p != npos && s[star_i] != '/') {
            p = star_p;
            i = ++star_i;
            continue;
        }
        if (dstar_p != npos) {
            star_p = npos;
            if (dstar_slash) {
                const size_t k = s.find('/', dstar_i);
                if (k == npos) return false;
                dstar_i = k + 1;
            } else {
                ++dstar_i;
            }
            p = dstar_p;
            i = dstar_i;
            continue;
        }
        return false;
    }
    while (p < pat.size() && pat[p] == '*') ++p;
    return p == pat.size();
}

// `path`: relative path with '/' or '\' separators.
inline bool glob_matches_path(const std::string& pattern, std::string path) {
    for (char& c : path) {
        if (c == '\\') c = '/';
    }
    if (pattern.find('/') == std::string::npos) {
        const size_t slash = path.rfind('/');
        return glob_match(pattern, slash == std::string::npos ? path : path.substr(slash + 1));
    }
    return glob_match(pattern, path);
}

} // namespace fastlog::cli
