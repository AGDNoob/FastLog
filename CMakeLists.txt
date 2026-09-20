cmake_minimum_required(VERSION 3.16)
project(fastlog VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Volle Optimierung aber ohne march=native damit es überall läuft
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG -flto -fomit-frame-pointer -funroll-loops")
set(CMAKE_EXE_LINKER_FLAGS_RELEASE "-flto -s")

# LTO anmachen falls der compiler das kann - macht nochmal paar % schneller
include(CheckIPOSupported)
check_ipo_supported(RESULT ipo_supported)
if(ipo_supported)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
endif()

add_executable(fastlog
    src/main.cpp
    src/analyzer.cpp
)

target_include_directories(fastlog PRIVATE src)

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
