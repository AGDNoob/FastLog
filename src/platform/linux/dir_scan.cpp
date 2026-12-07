// Linux directory listing with openat()/fdopendir()/readdir().
//
// Compared to std::filesystem::recursive_directory_iterator this
//   - uses d_type from readdir, so directories and regular files need no
//     stat at all; only text files get one fstatat() for their size,
//   - works relative to the parent directory's fd, so arbitrarily deep
//     trees never hit PATH_MAX,
//   - treats an unreadable subdirectory as "skip it" rather than an
//     exception that (previously) ended the whole scan.
// Directory symlinks are never followed (they can loop); symlinks to
// regular files are included, as before.

#include "../platform.hpp"
#include "../../analyzer.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fastlog::platform {

namespace {

void scan(int dir_fd, const std::string& dir_path, const std::string& rel, bool recursive,
          const std::string& prefix, std::vector<InputEntry>& out) {
    DIR* d = fdopendir(dir_fd);
    if (!d) {
        ::close(dir_fd);
        return;
    }
    while (const dirent* e = readdir(d)) {
        const char* name = e->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) continue;

        unsigned char type = e->d_type;
        struct stat st;
        bool have_stat = false;
        if (type == DT_UNKNOWN) { // some filesystems don't fill d_type
            if (fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
            have_stat = true;
            type = S_ISDIR(st.st_mode) ? DT_DIR : S_ISREG(st.st_mode) ? DT_REG : S_ISLNK(st.st_mode) ? DT_LNK : DT_UNKNOWN;
        }

        if (type == DT_DIR) {
            if (!recursive) continue;
            const int sub = openat(dir_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub >= 0) scan(sub, dir_path + '/' + name, rel + name + '/', true, prefix, out);
            continue;
        }
        if (type == DT_LNK) {
            // Follow to see what it is; only regular files are taken.
            if (fstatat(dir_fd, name, &st, 0) != 0 || !S_ISREG(st.st_mode)) continue;
            have_stat = true;
        } else if (type != DT_REG) {
            continue; // sockets, fifos, devices
        }
        if (!is_text_file_name(name)) continue;
        if (!have_stat && fstatat(dir_fd, name, &st, 0) != 0) continue;
        out.push_back({std::filesystem::path(dir_path + '/' + name), static_cast<uint64_t>(st.st_size),
                       prefix + rel + name});
    }
    closedir(d); // also closes dir_fd
}

} // namespace

std::vector<InputEntry> list_directory(const std::filesystem::path& dir, bool recursive,
                                       const std::string& display_prefix) {
    std::vector<InputEntry> files;
    files.reserve(1024);
    std::string root = dir.native();
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    const int fd = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) scan(fd, root, "", recursive, display_prefix, files);
    return files;
}

} // namespace fastlog::platform
