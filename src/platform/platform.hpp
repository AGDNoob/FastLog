#pragma once

// everything OS specific goes behind this header. windows/ and linux/ get
// picked by cmake, nothing else in the tree should have #ifdef _WIN32

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace fastlog {

struct InputEntry;

namespace platform {

// per-thread read buffer size, see the definitions
extern const size_t kReadBlockBytes;

// NOT safe to share between threads for parallel reads (sync handle on
// windows serializes everything), open one per reader
class InputFile {
public:
    InputFile() = default;
    ~InputFile() { close(); }
    InputFile(const InputFile&) = delete;
    InputFile& operator=(const InputFile&) = delete;

    // shares read/write/delete so logs being written/rotated still open
    bool open(const std::filesystem::path& path);
    uint64_t size() const noexcept { return size_; }

    // short read only at EOF (shrank) or error. this is why we don't mmap
    size_t read_at(uint64_t offset, char* buf, size_t len) noexcept;

    uint64_t refresh_size() noexcept;

    // {0,0} if unknown
    std::pair<uint64_t, uint64_t> identity() const noexcept;
    // finds the file again after a rename (rotation), empty if gone
    std::filesystem::path current_path() const;

    unsigned long error() const noexcept { return error_; }
    std::string describe_error() const;
    void close() noexcept;

private:
    intptr_t native_ = -1; // HANDLE or fd
    uint64_t size_ = 0;
    unsigned long error_ = 0;
};

class OutputFile {
public:
    OutputFile() = default;
    ~OutputFile() { close(); }
    OutputFile(const OutputFile&) = delete;
    OutputFile& operator=(const OutputFile&) = delete;

    bool create(const std::filesystem::path& path);
    bool append(const std::filesystem::path& path);
    bool write(const char* p, size_t n) noexcept;
    bool close() noexcept; // false if a write failed
    std::string describe_error() const;

private:
    intptr_t native_ = -1;
    unsigned long error_ = 0;
};

// sparse, takes no disk space
bool create_sparse_file(const std::filesystem::path& path, uint64_t size);

// linux: inside a private (0700) folder per process. guessable names right in /tmp
// are a gift to everyone else on that machine
std::filesystem::path make_temp_path(const std::string& suffix);
void remove_temp_folder(); // at exit, if there is one

void sleep_ms(unsigned ms);

// never follows dir symlinks/junctions (loops)
std::vector<InputEntry> list_directory(const std::filesystem::path& dir, bool recursive,
                                       const std::string& display_prefix);

// windows: \\?\ prefixed so long paths work. linux: as is
std::filesystem::path native_path(const std::filesystem::path& p);

void init_console();

// windows: turns on VT processing
bool stdout_supports_color();

// windows: from the wide command line, argv is ANSI only
std::vector<std::string> utf8_args(int argc, char* argv[]);

// gives up after ~10s
bool fetch_latest_version(const char* github_repo, std::string& version, std::string& error);

// process.cpp

struct ProcessSpec {
    std::vector<std::string> args; // full path
    std::vector<std::pair<std::string, std::string>> env;
    std::string input; // closed after writing
};

// blocks until it exits. on_output returning false or cancel kills it.
// -1 = couldn't start (see errors) or killed. no console window on windows
int run_process(const ProcessSpec& spec, const std::function<bool(const char*, size_t)>& on_output,
                std::string& errors, const std::atomic<bool>* cancel = nullptr);

// long running child we talk to over stdin/stdout (ssh to the agent).
// stderr is read on its own thread, last 64K kept
class Process {
public:
    Process();
    ~Process(); // kills it if still running
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    bool start(const ProcessSpec& spec, std::string& error,
               std::function<void(const char*, size_t)> on_stderr = {});
    bool write(const char* p, size_t n); // false once it's gone
    void close_input();
    size_t read(char* buf, size_t n); // blocks, 0 at the end
    void kill();
    int wait(); // -1 if killed or never ran
    std::string errors() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// UINT64_MAX if unknown
uint64_t free_space(const std::filesystem::path& path);

// windows checks System32 and System32\OpenSSH before PATH
std::filesystem::path find_program(const std::string& name);

std::filesystem::path self_path();

bool stdin_is_terminal();
bool stderr_is_terminal();
size_t read_stdin(char* buf, size_t n);
// no echo, also with redirected stdin/stdout. false if no terminal
bool read_password(const std::string& prompt, std::string& password);
// works in the GUI exe too
void write_stdout(const std::string& s);

// ctrl+c / SIGTERM just set a flag so we can clean up temp files
void catch_interrupt();
bool interrupted();

} // namespace platform

// defined in analyzer.cpp
bool is_text_file_name(const std::string& filename_utf8);

} // namespace fastlog
