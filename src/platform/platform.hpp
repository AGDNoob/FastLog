#pragma once

// Everything that differs between operating systems lives behind this
// header. Each platform has its own implementation directory, chosen by
// CMakeLists.txt at configure time:
//
//   src/platform/windows/   Win32 API (ReadFile, FindFirstFileExW, ...)
//   src/platform/linux/     POSIX/Linux (pread, openat/readdir, ...)
//
// The rest of the code base (kernels, analyzer, thread pool, CLI) is
// shared and contains no OS-specific code.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace fastlog {

struct InputEntry; // analyzer.hpp

namespace platform {

// Size of the per-thread read buffer used for all file reading (see
// read_buffer.hpp). Chosen per platform from measurements -- see the
// comment next to each definition.
extern const size_t kReadBlockBytes;

// Read-only file with positional reads. Not copyable. Positional reads on
// one InputFile from several threads are NOT guaranteed to run in
// parallel (on Windows a synchronous handle serializes its I/O), so
// parallel readers each open their own InputFile.
class InputFile {
public:
    InputFile() = default;
    ~InputFile() { close(); }
    InputFile(const InputFile&) = delete;
    InputFile& operator=(const InputFile&) = delete;

    // Opens for reading, sharing read/write/delete with other processes so
    // logs that are still being written (or rotated) can be read.
    bool open(const std::filesystem::path& path);
    uint64_t size() const noexcept { return size_; }

    // Reads up to `len` bytes at `offset`; returns the number read. Fewer
    // than `len` only at end of file (it shrank) or on error (error() is
    // then non-zero) -- never a crash, unlike a memory mapping of a file
    // that gets truncated underneath us.
    size_t read_at(uint64_t offset, char* buf, size_t len) noexcept;

    // Size on disk now (the file may have grown since open); size() is
    // updated too. Used to follow growing logs.
    uint64_t refresh_size() noexcept;

    // Which file this is (volume and file index, device and inode), to tell
    // whether a path still names the file that is open. {0, 0} if unknown.
    std::pair<uint64_t, uint64_t> identity() const noexcept;
    // A path that opens this same file now, also after it was renamed (log
    // rotation); empty if there is none.
    std::filesystem::path current_path() const;

    unsigned long error() const noexcept { return error_; }
    std::string describe_error() const;
    void close() noexcept;

private:
    intptr_t native_ = -1; // HANDLE or file descriptor
    uint64_t size_ = 0;
    unsigned long error_ = 0;
};

// Write-only file (decompressed .gz input, exports). Not copyable.
class OutputFile {
public:
    OutputFile() = default;
    ~OutputFile() { close(); }
    OutputFile(const OutputFile&) = delete;
    OutputFile& operator=(const OutputFile&) = delete;

    bool create(const std::filesystem::path& path); // creates or truncates
    bool append(const std::filesystem::path& path); // opens for writing at the end (creates it if needed)
    bool write(const char* p, size_t n) noexcept;
    bool close() noexcept; // false if a write failed
    std::string describe_error() const;

private:
    intptr_t native_ = -1;
    unsigned long error_ = 0;
};

// Creates (or truncates) a file of `size` bytes that takes no space on disk
// (a sparse file of zeros).
bool create_sparse_file(const std::filesystem::path& path, uint64_t size);

// A new, unique file name in the system's temp directory ("fastlog-...").
std::filesystem::path make_temp_path(const std::string& suffix);

void sleep_ms(unsigned ms);

// Lists the text files under `dir` (see is_text_file_name). Display names
// are paths relative to `dir`, prefixed with `display_prefix`. Never
// follows directory symlinks/junctions (they can loop); unreadable
// subdirectories are skipped.
std::vector<InputEntry> list_directory(const std::filesystem::path& dir, bool recursive,
                                       const std::string& display_prefix);

// Path in the form the OS APIs above need. Windows: absolute, normalized,
// "\\?\"-prefixed, so paths longer than MAX_PATH work. Linux: unchanged.
std::filesystem::path native_path(const std::filesystem::path& p);

// Process setup (Windows: console output in UTF-8).
void init_console();

// True if standard output is a terminal that understands ANSI color codes
// (Windows: turns on VT processing for the console).
bool stdout_supports_color();

// Command line arguments (without the program name) as UTF-8. Windows:
// from the wide command line, since argv is limited to the ANSI code page.
std::vector<std::string> utf8_args(int argc, char* argv[]);

// Latest released version on GitHub ("1.2.3", without a leading "v").
// false + a reason (no connection, no release yet, rate limit, ...) if it
// can't be found out. Gives up after about 10 seconds.
bool fetch_latest_version(const char* github_repo, std::string& version, std::string& error);

// ---- Other programs, standard input, the terminal (process.cpp) ----------

struct ProcessSpec {
    std::vector<std::string> args; // args[0]: the program, a full path (see find_program)
    std::vector<std::pair<std::string, std::string>> env; // set in its environment, besides ours
    std::string input; // written to its standard input, which is then closed
};

// Runs a program and waits until it ends. Its standard output is handed to
// `on_output` piece by piece (on this thread); if that returns false, or
// `cancel` becomes true, the program is stopped. `errors` gets the end of
// its error output. Returns its exit code; -1 if it couldn't be started
// (`errors` says why) or was stopped. The program gets no console window.
int run_process(const ProcessSpec& spec, const std::function<bool(const char*, size_t)>& on_output,
                std::string& errors, const std::atomic<bool>* cancel = nullptr);

// Full path of a program by name ("curl", "sftp"). Windows looks in
// System32 and System32\OpenSSH first (both come with Windows 10 and 11),
// then in PATH; Linux searches PATH. Empty if it isn't installed.
std::filesystem::path find_program(const std::string& name);

// Path of the running program.
std::filesystem::path self_path();

bool stdin_is_terminal();
bool stderr_is_terminal();
// Reads standard input (binary). 0 at its end or on an error.
size_t read_stdin(char* buf, size_t n);
// Asks for a password on the terminal without showing it, also when
// standard input and output are redirected. false if there is no terminal.
bool read_password(const std::string& prompt, std::string& password);
// Writes to standard output directly (also works in the window program).
void write_stdout(const std::string& s);

// After catch_interrupt(), Ctrl+C (and SIGTERM) only sets a flag that
// interrupted() returns, so the program can end normally (and remove its
// temporary files).
void catch_interrupt();
bool interrupted();

} // namespace platform

// Shared helper used by both platforms' directory listing: which file
// names count as text files (by extension; extension-less names and
// dotfiles count too). Defined in analyzer.cpp.
bool is_text_file_name(const std::string& filename_utf8);

} // namespace fastlog
