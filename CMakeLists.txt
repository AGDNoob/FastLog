cmake_minimum_required(VERSION 3.16)
project(fastlog VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# A plain `cmake -B build` with no -DCMAKE_BUILD_TYPE picks no
# build type at all on single-config generators (Makefiles, Ninja), which
# means NONE of the flags below apply -- a tool whose entire pitch is
# speed would silently build completely unoptimized. Default to Release
# unless the user (or a multi-config generator, which ignores this
# variable) says otherwise.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "RelWithDebInfo" "MinSizeRel")
endif()

# These flags are GCC/Clang syntax; setting them unconditionally
# would hand MSVC (or any future compiler) a command line it can't parse.
# There is no MSVC build today (the SIMD code uses
# __attribute__((target(...))), __builtin_ctz, __builtin_popcount, all
# GCC/Clang-only), but gating on
# compiler ID costs nothing now and avoids a landmine if that changes.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # Volle Optimierung aber ohne march=native damit es überall läuft
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG -flto -fomit-frame-pointer -funroll-loops")
    set(CMAKE_EXE_LINKER_FLAGS_RELEASE "-flto -s")
endif()

# LTO anmachen falls der compiler das kann - macht nochmal paar % schneller
include(CheckIPOSupported)
check_ipo_supported(RESULT ipo_supported)
if(ipo_supported)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
endif()

# Nothing in this build previously linked pthread explicitly.
# GCC/glibc >= 2.34 folds libpthread into libc, which is why this didn't
# crash during development, but any older glibc (still common: Ubuntu
# 20.04, Debian 10/11, RHEL/CentOS 7-8) fails every std::thread call with
# "Enable multithreading to use std::thread" at runtime. find_package
# handles both -pthread (compile) and -lpthread (link) correctly across
# toolchains, unlike hand-adding "-pthread" to flags.
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

add_executable(fastlog
    src/main.cpp
    src/analyzer.cpp
)

target_include_directories(fastlog PRIVATE src)
target_link_libraries(fastlog PRIVATE Threads::Threads)

# Windows braucht wininet für Update-Check
if(WIN32)
    target_link_libraries(fastlog PRIVATE wininet)
endif()

# Für cmake install falls jemand das braucht
install(TARGETS fastlog DESTINATION bin)

# ============================================================================
# Tests -- a single self-contained executable, no test
# framework dependency (see tests/test_fastlog.cpp for rationale), plus a
# handful of CTest-driven CLI smoke/golden checks against the real binary.
# ============================================================================
enable_testing()

add_executable(fastlog_tests tests/test_fastlog.cpp)
target_include_directories(fastlog_tests PRIVATE src)
target_link_libraries(fastlog_tests PRIVATE Threads::Threads)
add_test(NAME kernel_tests COMMAND fastlog_tests)

# CLI-level smoke tests against the real executable. Kept deliberately
# small and limited to behavior that is stable over time.
add_test(NAME cli_no_args_fails COMMAND fastlog)
set_tests_properties(cli_no_args_fails PROPERTIES WILL_FAIL TRUE)

add_test(NAME cli_version COMMAND fastlog --version)
set_tests_properties(cli_version PROPERTIES PASS_REGULAR_EXPRESSION "FastLog v")

add_test(NAME cli_help COMMAND fastlog --help)
set_tests_properties(cli_help PROPERTIES PASS_REGULAR_EXPRESSION "Usage:")

add_test(NAME cli_missing_path_fails COMMAND fastlog /no/such/path/should/exist)
set_tests_properties(cli_missing_path_fails PROPERTIES WILL_FAIL TRUE)

# Permanent regression: a file with known non-ASCII bytes must be
# reported as UTF-8 with ascii_ratio < 100%, not silently misdetected as
# pure ASCII (see tests/fixtures/non_ascii.txt).
# Uses a small dedicated fixture rather than relying on incidental
# non-ASCII bytes in a source file's comments, which could change for
# unrelated reasons.
add_test(NAME cli_b1_non_ascii_encoding
         COMMAND fastlog "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/non_ascii.txt")
set_tests_properties(cli_b1_non_ascii_encoding PROPERTIES
    PASS_REGULAR_EXPRESSION "encoding=UTF-8")

# End-to-end kernel regression test: runs the REAL fastlog
# executable -- not kernel functions called in-process -- against a
# multi-megabyte fixture under every kernel. See tests/cli_regression.cpp
# for why this exists: it is the only test in this suite that would have
# caught (and does catch, per its own commit history) a real crash that
# the in-process differential tests missed because the compiler inlined
# the bug away in that context.
add_executable(cli_regression_test tests/cli_regression.cpp)
add_test(NAME cli_kernel_regression COMMAND cli_regression_test $<TARGET_FILE:fastlog>)
