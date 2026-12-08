cmake_minimum_required(VERSION 3.16)
project(fastlog VERSION 1.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Without -DCMAKE_BUILD_TYPE, Ninja and Makefiles build without any
# optimization. Default to Release.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "RelWithDebInfo" "MinSizeRel")
endif()

# GCC/Clang flags (the SIMD code needs GCC or Clang anyway).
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

# MinGW: link libstdc++, libgcc and winpthread statically. Otherwise the
# .exe needs MinGW's DLLs, and picks up wrong ones from PATH (Git for
# Windows ships a different libstdc++-6.dll: crash with 0xC0000139).
if(MINGW)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static")
endif()

# Linux release builds: fully static, so one binary runs on every
# distribution regardless of its glibc version.
option(FASTLOG_STATIC "Link the executables fully statically" OFF)
if(FASTLOG_STATIC AND NOT MINGW)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static")
endif()

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# Platform layer: one implementation directory per OS behind
# src/platform/platform.hpp. Everything else is shared.
if(WIN32)
    set(FASTLOG_PLATFORM_DIR src/platform/windows)
elseif(UNIX)
    set(FASTLOG_PLATFORM_DIR src/platform/linux) # POSIX; also the basis for macOS/BSD
else()
    message(FATAL_ERROR "Unsupported platform")
endif()

# Everything except the front ends: analysis engine + platform layer.
add_library(fastlog_core STATIC
    src/analyzer.cpp
    src/inspect/matcher.cpp
    src/inspect/inspector.cpp
    src/inspect/line_reader.cpp
    src/inspect/regex.cpp
    src/inspect/timestamp.cpp
    src/inspect/fields.cpp
    src/inspect/textscan.cpp
    src/io/gzip.cpp
    src/io/temp_files.cpp
    ${FASTLOG_PLATFORM_DIR}/file_io.cpp
    ${FASTLOG_PLATFORM_DIR}/dir_scan.cpp
    ${FASTLOG_PLATFORM_DIR}/system.cpp
)
target_include_directories(fastlog_core PUBLIC src)
target_link_libraries(fastlog_core PUBLIC Threads::Threads)
if(WIN32)
    # wininet: update check; shell32: CommandLineToArgvW
    target_link_libraries(fastlog_core PUBLIC wininet shell32)
endif()

# Command line version.
add_executable(fastlog src/main.cpp src/cli/report.cpp src/cli/follow.cpp)
target_link_libraries(fastlog PRIVATE fastlog_core)

# Graphical version: own software renderer + the OS's window, nothing else
# (Windows: user32/gdi32; Linux: X11 wire protocol over a socket, no libX11).
# Fonts are compiled in (src/gui/font_data.inc, made by tools/fontgen.cpp).
add_library(fastlog_gui STATIC
    src/gui/canvas.cpp
    src/gui/ui.cpp
    src/gui/app.cpp
    ${FASTLOG_PLATFORM_DIR}/window.cpp
)
target_link_libraries(fastlog_gui PUBLIC fastlog_core)
if(WIN32)
    target_link_libraries(fastlog_gui PUBLIC ole32 uuid gdi32 user32)
    add_executable(fastlog-gui WIN32 src/gui/main_gui.cpp assets/fastlog.rc)
    if(MINGW)
        target_link_options(fastlog-gui PRIVATE -municode) # wWinMain
    endif()
else()
    add_executable(fastlog-gui src/gui/main_gui.cpp)
endif()
target_link_libraries(fastlog-gui PRIVATE fastlog_gui)

# Für cmake install falls jemand das braucht
install(TARGETS fastlog fastlog-gui DESTINATION bin)
if(UNIX AND NOT APPLE)
    # menu entry + icon for the GUI
    install(FILES assets/fastlog.desktop DESTINATION share/applications)
    install(FILES assets/fastlog.png DESTINATION share/icons/hicolor/256x256/apps)
endif()

# ============================================================================
# Tests: test programs without a framework, plus CLI checks that run the
# real fastlog binary.
# ============================================================================
enable_testing()

add_executable(fastlog_tests tests/test_fastlog.cpp)
target_link_libraries(fastlog_tests PRIVATE fastlog_core)
add_test(NAME kernel_tests COMMAND fastlog_tests)

add_executable(fastlog_inspect_tests tests/test_inspect.cpp)
target_link_libraries(fastlog_inspect_tests PRIVATE fastlog_core)
add_test(NAME inspect_tests COMMAND fastlog_inspect_tests)

# Regex, timestamps, fields, globs, gzip, multi-line entries, fast search path
add_executable(fastlog_format_tests tests/test_formats.cpp)
target_link_libraries(fastlog_format_tests PRIVATE fastlog_core)
add_test(NAME format_tests COMMAND fastlog_format_tests)

add_executable(fastlog_gui_live_tests tests/test_gui_live.cpp)
target_link_libraries(fastlog_gui_live_tests PRIVATE fastlog_gui)
add_test(NAME gui_live_tests COMMAND fastlog_gui_live_tests)
add_executable(fastlog_robust_tests tests/test_robust.cpp)
target_link_libraries(fastlog_robust_tests PRIVATE fastlog_gui)
add_test(NAME robust_tests COMMAND fastlog_robust_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")

add_executable(fastlog_feature_tests tests/test_features.cpp)
target_link_libraries(fastlog_feature_tests PRIVATE fastlog_core)
add_test(NAME feature_tests COMMAND fastlog_feature_tests "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")

# CLI checks against the real executable.
add_test(NAME cli_no_args_fails COMMAND fastlog)
set_tests_properties(cli_no_args_fails PROPERTIES WILL_FAIL TRUE)

add_test(NAME cli_version COMMAND fastlog --version)
set_tests_properties(cli_version PROPERTIES PASS_REGULAR_EXPRESSION "FastLog [0-9]+[.][0-9]+")

add_test(NAME cli_help COMMAND fastlog --help)
set_tests_properties(cli_help PROPERTIES PASS_REGULAR_EXPRESSION "Usage:")

add_test(NAME cli_missing_path_fails COMMAND fastlog /no/such/path/should/exist)
set_tests_properties(cli_missing_path_fails PROPERTIES WILL_FAIL TRUE)

# A file with non-ASCII bytes is UTF-8 with ascii_ratio < 100%.
add_test(NAME cli_b1_non_ascii_encoding
         COMMAND fastlog "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/non_ascii.txt")
set_tests_properties(cli_b1_non_ascii_encoding PROPERTIES
    PASS_REGULAR_EXPRESSION "encoding=UTF-8")

# Runs the fastlog binary under every kernel on a multi-megabyte input
# (catches bugs that only show up in the optimized, linked program).
add_executable(cli_regression_test tests/cli_regression.cpp)
add_test(NAME cli_kernel_regression COMMAND cli_regression_test $<TARGET_FILE:fastlog>)

# A UTF-8 BOM is metadata, not content: a pure-ASCII file with a BOM must
# report 100% ASCII and a first-line length that excludes the 3 BOM bytes.
add_test(NAME cli_bom_not_counted_as_content
         COMMAND fastlog "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/bom_ascii.txt")
set_tests_properties(cli_bom_not_counted_as_content PROPERTIES
    PASS_REGULAR_EXPRESSION "max_line_length=3[\r\n]+encoding=UTF-8 [(]BOM[)].*ascii_ratio=100[.]00%")

# --flat must be honored in any position after the path, not only argv[2].
add_test(NAME cli_flat_after_threads
         COMMAND fastlog "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/flat_dir" --threads 2 --flat)
set_tests_properties(cli_flat_after_threads PROPERTIES
    PASS_REGULAR_EXPRESSION "file=top.txt" FAIL_REGULAR_EXPRESSION "nested.txt")

# --threads with a missing/non-numeric value is an error, not silently ignored.
add_test(NAME cli_threads_invalid_fails
         COMMAND fastlog "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/bom_ascii.txt" --threads abc)
set_tests_properties(cli_threads_invalid_fails PROPERTIES WILL_FAIL TRUE)

# A huge --threads value is clamped instead of spawning billions of threads.
add_test(NAME cli_threads_huge_clamped
         COMMAND fastlog "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/bom_ascii.txt" --threads 4000000000)
set_tests_properties(cli_threads_huge_clamped PROPERTIES TIMEOUT 10 PASS_REGULAR_EXPRESSION "lines=1")

# Unknown options are an error (exit 2), not silently ignored.
add_test(NAME cli_unknown_option_fails COMMAND fastlog --flta "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/latin1.txt")
set_tests_properties(cli_unknown_option_fails PROPERTIES WILL_FAIL TRUE)

# UTF-16 files get their own scanner: 2 lines "hi" / "world", CRLF.
add_test(NAME cli_utf16_le COMMAND fastlog "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/utf16le_bom.txt")
set_tests_properties(cli_utf16_le PROPERTIES
    PASS_REGULAR_EXPRESSION "lines=2[\r\n]+.*max_line_length=5[\r\n]+encoding=UTF-16 LE[\r\n]+line_ending=CRLF")

# Invalid UTF-8 (Latin-1 bytes) is reported as 8-bit, not as UTF-8.
add_test(NAME cli_latin1_detected COMMAND fastlog "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/latin1.txt")
set_tests_properties(cli_latin1_detected PROPERTIES PASS_REGULAR_EXPRESSION "encoding=8-bit")

# Directory scans report paths relative to the root, so same-named files
# in different subdirectories are distinguishable.
add_test(NAME cli_relative_names COMMAND fastlog "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/flat_dir")
set_tests_properties(cli_relative_names PROPERTIES PASS_REGULAR_EXPRESSION "file=sub[/\\]nested.txt")

# ---- Log analysis (levels, keywords, search) ----
set(APP_LOG "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/app.log")
add_test(NAME cli_default_counts_errors COMMAND fastlog ${APP_LOG})
set_tests_properties(cli_default_counts_errors PROPERTIES PASS_REGULAR_EXPRESSION "errors=3[\r\n]+warnings=1")

# --errors: ERROR/FATAL entries; the Traceback below the FATAL line belongs to it
add_test(NAME cli_errors_lines COMMAND fastlog --errors ${APP_LOG})
set_tests_properties(cli_errors_lines PROPERTIES
    PASS_REGULAR_EXPRESSION "^4:[^\r\n]*ERROR failed[^\r\n]*[\r\n]+6:[^\r\n]*[\r\n]+7:[^\r\n]*FATAL[^\r\n]*[\r\n]+8:Traceback[^\r\n]*[\r\n]+9:  File[^\r\n]*[\r\n]+10:RuntimeError"
    FAIL_REGULAR_EXPRESSION "INFO|DEBUG|WARN")

add_test(NAME cli_search_count COMMAND fastlog -c -e disk ${APP_LOG})
set_tests_properties(cli_search_count PROPERTIES PASS_REGULAR_EXPRESSION "^1[\r\n]")

add_test(NAME cli_search_and_level COMMAND fastlog -E -e sqlite -x 10:00:09 ${APP_LOG})
set_tests_properties(cli_search_and_level PROPERTIES PASS_REGULAR_EXPRESSION "^4:[^\r\n]*[\r\n]+$")

add_test(NAME cli_context COMMAND fastlog -e FATAL -C 1 ${APP_LOG})
set_tests_properties(cli_context PROPERTIES PASS_REGULAR_EXPRESSION "^6-[^\r\n]*[\r\n]+7:[^\r\n]*[\r\n]+8-Traceback")

# Exit status 1 when nothing matches (grep convention).
add_test(NAME cli_no_match_exit_1 COMMAND fastlog -e no_such_text ${APP_LOG})
set_tests_properties(cli_no_match_exit_1 PROPERTIES WILL_FAIL TRUE)

add_test(NAME cli_summary COMMAND fastlog -s ${APP_LOG})
set_tests_properties(cli_summary PROPERTIES
    PASS_REGULAR_EXPRESSION "2  ERROR +L4  ERROR failed to open /var/data/db.sqlite: permission denied")

add_test(NAME cli_json COMMAND fastlog --json -W ${APP_LOG})
set_tests_properties(cli_json PROPERTIES
    PASS_REGULAR_EXPRESSION "\"matching_lines\":7.*\"line\":3,\"level\":\"warn\"")

add_test(NAME cli_bundled_flags COMMAND fastlog -ic -e DISK ${APP_LOG})
set_tests_properties(cli_bundled_flags PROPERTIES PASS_REGULAR_EXPRESSION "^1[\r\n]")

add_test(NAME cli_exclude_needs_selection COMMAND fastlog -x foo ${APP_LOG})
set_tests_properties(cli_exclude_needs_selection PROPERTIES WILL_FAIL TRUE)

# ---- Search features
add_test(NAME cli_regex COMMAND fastlog -c -r "db\\.[a-z]+: permission" ${APP_LOG})
set_tests_properties(cli_regex PROPERTIES PASS_REGULAR_EXPRESSION "^2[\r\n]")

add_test(NAME cli_regex_invalid_fails COMMAND fastlog -r "(unclosed" ${APP_LOG})
set_tests_properties(cli_regex_invalid_fails PROPERTIES WILL_FAIL TRUE)

add_test(NAME cli_only_matching COMMAND fastlog -o -r "/var/[a-z/]+[.]sqlite" ${APP_LOG})
set_tests_properties(cli_only_matching PROPERTIES PASS_REGULAR_EXPRESSION "^4:/var/data/db.sqlite[\r\n]+6:/var/data/db.sqlite[\r\n]+$")

add_test(NAME cli_and COMMAND fastlog -e failed -a 10:00:09 ${APP_LOG})
set_tests_properties(cli_and PROPERTIES PASS_REGULAR_EXPRESSION "^6:[^\r\n]*[\r\n]+$")

add_test(NAME cli_since_until COMMAND fastlog -c --since "2024-05-01 10:00:04" --until "2024-05-01 10:00:09" ${APP_LOG})
set_tests_properties(cli_since_until PROPERTIES PASS_REGULAR_EXPRESSION "^2[\r\n]")

add_test(NAME cli_where COMMAND fastlog -c --where "status>=500" "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/gz/sample.txt")
set_tests_properties(cli_where PROPERTIES PASS_REGULAR_EXPRESSION "^[1-9][0-9]*[\r\n]")

add_test(NAME cli_gzip COMMAND fastlog -c -e timeout "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/gz/sample_dynamic.gz")
add_test(NAME cli_gzip_plain COMMAND fastlog -c -e timeout "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/gz/sample.txt")
# (both must print the same count; checked by feature_tests in-process, here only that .gz works)

add_test(NAME cli_glob COMMAND fastlog -l -e timeout --glob "*_multi.gz" "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/gz")
set_tests_properties(cli_glob PROPERTIES PASS_REGULAR_EXPRESSION "^sample_multi[.]gz[\r\n]+$")

add_test(NAME cli_follow_rejects_count COMMAND fastlog -f -c ${APP_LOG})
set_tests_properties(cli_follow_rejects_count PROPERTIES WILL_FAIL TRUE)

add_test(NAME cli_merge COMMAND fastlog -E --merge ${APP_LOG} "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/gz/sample_stored.gz")
set_tests_properties(cli_merge PROPERTIES PASS_REGULAR_EXPRESSION "app[.]log:4:")

# GUI: renders the analysis view of app.log offscreen (no display needed):
# exercises the renderer, fonts, layout and the background analysis.
add_test(NAME gui_offscreen_render
         COMMAND fastlog-gui --screenshot ${CMAKE_CURRENT_BINARY_DIR}/gui_smoke.png --size 1000x700 --select 3 ${APP_LOG})
add_test(NAME gui_offscreen_render_hidpi
         COMMAND fastlog-gui --screenshot ${CMAKE_CURRENT_BINARY_DIR}/gui_smoke_200.png --size 2000x1400 --scale 200
                 --search denied ${APP_LOG})
