#pragma once

#include <string>

namespace fastlog::cli {

// options that eat the next argument. used before the real parsing, so that
// `-e -foo` searches for "-foo" instead of treating it as more options.
// new option with a value -> add it here!
inline bool takes_value(const std::string& a) {
    static const char* const kOptions[] = {
        "-e", "-r", "-a", "-x", "-m", "-j", "-A", "-B", "-C",
        "--search", "--regex", "--and", "--exclude", "--where", "--level", "--since", "--until",
        "--max-count", "--context", "--top", "--tail", "--threads", "--user", "--interval", "--glob",
        "--baseline", "--save-baseline", "--color", "--colour", "--remove-agent"};
    for (const char* o : kOptions) {
        if (a == o) return true;
    }
    return false;
}

} // namespace fastlog::cli
