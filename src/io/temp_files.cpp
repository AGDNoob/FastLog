#include "temp_files.hpp"
#include "../platform/platform.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

namespace fastlog::io {

namespace {

struct Registry {
    std::mutex mu;
    std::vector<std::filesystem::path> files;
};

Registry& registry() {
    static Registry* r = [] {
        auto* reg = new Registry; // never destroyed: used from atexit
        std::atexit(remove_all_temp_files);
        return reg;
    }();
    return *r;
}

} // anonymous namespace

std::filesystem::path new_temp_file(const std::string& suffix) {
    const std::filesystem::path p = platform::make_temp_path(suffix);
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mu);
    r.files.push_back(p);
    return p;
}

void remove_temp_file(const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::remove(platform::native_path(p), ec);
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mu);
    r.files.erase(std::remove(r.files.begin(), r.files.end(), p), r.files.end());
}

void remove_all_temp_files() {
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mu);
    for (const auto& p : r.files) {
        std::error_code ec;
        std::filesystem::remove(platform::native_path(p), ec);
    }
    r.files.clear();
    platform::remove_temp_folder();
}

std::string size_text(uint64_t bytes) {
    const char* units[] = {"bytes", "KB", "MB", "GB", "TB", "PB"};
    double v = static_cast<double>(bytes);
    int u = 0;
    while (v >= 1000 && u < 5) {
        v /= 1000;
        ++u;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), u == 0 ? "%.0f %s" : "%.1f %s", v, units[u]);
    return buf;
}

} // namespace fastlog::io
