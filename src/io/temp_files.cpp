#include "temp_files.hpp"
#include "../platform/platform.hpp"

#include <algorithm>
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
}

} // namespace fastlog::io
