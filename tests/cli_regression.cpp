// End-to-end regression test: runs the REAL fastlog executable (not the
// kernel functions in-process) against a multi-megabyte fixture, once per
// kernel. This exists because of a real bug this project shipped and
// caught only by manual testing: the kernel differential tests in
// test_fastlog.cpp call avx2::scan_range/sse2::scan_range directly from
// within a small, hot test loop, which the compiler is free to inline
// completely -- and did, on this project's actual bug, hiding it
// entirely. The bug (see avx2.hpp's detail::flush_accumulators doc
// comment) only manifested through a genuine non-inlined call crossing
// the Windows x64 ABI boundary with a __m256i parameter, which only
// happens when the code runs the way the real binary actually calls it:
// main.cpp -> analyzer.cpp -> kernel::scan_range (a runtime switch,
// deterring inlining) -> avx2::scan_range in a separate translation unit.
// No amount of in-process kernel testing on small inputs would have
// caught it; running the actual compiled fastlog.exe against an actual
// multi-megabyte file does, immediately (it segfaults). This test is
// that check, kept permanently so the class of bug cannot silently come
// back.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
    #include <windows.h>
#endif

namespace {

// Deterministic fixture, deliberately well above the 4 MiB
// parallel-split threshold used elsewhere in the project, and NOT a
// round power-of-two multiple of the SIMD block size, so both the main
// vector loop and the scalar tail get exercised.
void write_fixture(const std::string& path, size_t target_bytes) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    size_t written = 0;
    long line_no = 0;
    while (written < target_bytes) {
        ++line_no;
        std::string line = std::to_string(line_no) + ",INFO;host:key=value\tend|ok " +
                            std::string(static_cast<size_t>(line_no % 7), ' ') + "\n";
        f << line;
        written += line.size();
    }
}

std::string read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Sets FASTLOG_KERNEL in THIS process (so std::system's child inherits it
// via normal process environment inheritance) rather than embedding
// `set`/`export` in the shell command string -- shell env-var syntax
// differs across cmd.exe/sh AND, empirically, embedding `set VAR=val &&
// cmd` in a std::system() call on this toolchain did not reliably reach
// the child (a forced "scalar" run still exhibited the AVX2 crash this
// test exists to catch, i.e. the override silently failed to apply).
// Setting the variable directly via the OS API and letting std::system
// inherit the current environment is unambiguous on both platforms.
void set_kernel_env(const char* kernel_override) {
    const char* value = kernel_override ? kernel_override : "";
#ifdef _WIN32
    SetEnvironmentVariableA("FASTLOG_KERNEL", value);
#else
    setenv("FASTLOG_KERNEL", value, 1);
#endif
}

// Runs `fastlog_path fixture_path` with FASTLOG_KERNEL forced to exactly
// `kernel_override` (nullptr explicitly clears it, so the "auto dispatch"
// test case is deterministic even if a developer happens to have the
// variable set in their shell), redirecting stdout to a temp file and
// returning (exit_code, stdout). Uses std::system + shell redirection
// (not popen/_popen) so the exact same command syntax works on both
// MinGW (Windows) and Linux -- both platforms' default shells understand
// `> file`, and env propagation no longer depends on shell syntax at all
// (see set_kernel_env above).
std::pair<int, std::string> run_fastlog(const std::string& fastlog_path, const std::string& fixture_path,
                                         const char* kernel_override, const std::string& out_path) {
    set_kernel_env(kernel_override);
#ifdef _WIN32
    // cmd.exe /c (what std::system() uses under the hood on Windows) has
    // a well-known quirk: if the command line starts with a quoted token
    // and contains more than one quoted segment, it can fail to find the
    // program at all ("... is either misspelled or could not be found"),
    // because it does not treat the leading quote as belonging to the
    // executable path the way a normal shell would. The documented
    // workaround is to wrap the ENTIRE command line in one more pair of
    // quotes, which cmd.exe special-cases by stripping before parsing.
    std::string inner = "\"" + fastlog_path + "\" \"" + fixture_path + "\" > \"" + out_path + "\" 2>&1";
    std::string cmd = "\"" + inner + "\"";
#else
    std::string cmd = "'" + fastlog_path + "' '" + fixture_path + "' > '" + out_path + "' 2>&1";
#endif
    int rc = std::system(cmd.c_str());
    return {rc, read_file(out_path)};
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: cli_regression <path-to-fastlog-executable>\n");
        return 2;
    }
    std::string fastlog_path = argv[1];
    std::string fixture_path = "cli_regression_fixture.log";
    std::string out_path = "cli_regression_out.txt";

    write_fixture(fixture_path, 6 * 1024 * 1024 + 12345); // > 4MB threshold, not block-aligned

    struct Run { const char* label; const char* kernel_env; };
    Run runs[] = {
        {"auto (real dispatch)", nullptr},
        {"scalar", "scalar"},
        {"sse2", "sse2"},
        {"avx2", "avx2"},
    };

    int failures = 0;
    std::string reference;
    bool have_reference = false;

    for (const auto& run : runs) {
        auto [rc, output] = run_fastlog(fastlog_path, fixture_path, run.kernel_env, out_path);
        if (rc != 0) {
            std::fprintf(stderr, "FAIL: fastlog exited with code %d for kernel=%s (output follows)\n%s\n", rc,
                         run.label, output.c_str());
            ++failures;
            continue;
        }
        if (!have_reference) {
            reference = output;
            have_reference = true;
        } else if (output != reference) {
            std::fprintf(stderr, "FAIL: output for kernel=%s differs from the first successful run\n", run.label);
            ++failures;
        }
    }

    std::remove(fixture_path.c_str());
    std::remove(out_path.c_str());

    std::fprintf(stderr, "cli_regression: %d failures\n", failures);
    return failures == 0 ? 0 : 1;
}
