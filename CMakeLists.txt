cmake_minimum_required(VERSION 3.16)
project(fastlog VERSION 1.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# no build type = no optimization with ninja/make, so default to Release
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "RelWithDebInfo" "MinSizeRel")
endif()

# gcc/clang only, the SIMD code needs it anyway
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

# mingw: link the runtime statically. otherwise git for windows ships its own
# libstdc++-6.dll and you get 0xC0000139 for free
if(MINGW)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static")
endif()

# linux release: fully static so it runs regardless of glibc version
option(FASTLOG_STATIC "Link the executables fully statically" OFF)
if(FASTLOG_STATIC AND NOT MINGW)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static")
endif()

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

# one dir per OS behind platform.hpp
if(WIN32)
    set(FASTLOG_PLATFORM_DIR src/platform/windows)
elseif(UNIX)
    set(FASTLOG_PLATFORM_DIR src/platform/linux) # POSIX; also the basis for macOS/BSD
else()
    message(FATAL_ERROR "Unsupported platform")
endif()

# everything but the frontends
add_library(fastlog_core STATIC
    src/analyzer.cpp
    src/inspect/matcher.cpp
    src/inspect/inspector.cpp
    src/inspect/line_reader.cpp
    src/inspect/regex.cpp
    src/inspect/timestamp.cpp
    src/inspect/fields.cpp
    src/inspect/textscan.cpp
    src/inspect/search_syntax.cpp
    src/io/gzip.cpp
    src/io/temp_files.cpp
    src/io/source.cpp
    src/io/sha256.cpp
    src/io/ssh.cpp
    src/io/wire.cpp
    src/io/remote_logs.cpp
    ${FASTLOG_PLATFORM_DIR}/file_io.cpp
    ${FASTLOG_PLATFORM_DIR}/dir_scan.cpp
    ${FASTLOG_PLATFORM_DIR}/system.cpp
    ${FASTLOG_PLATFORM_DIR}/process.cpp
)
target_include_directories(fastlog_core PUBLIC src)
target_link_libraries(fastlog_core PUBLIC Threads::Threads)
if(WIN32)
    # wininet = update check, shell32 = CommandLineToArgvW
    target_link_libraries(fastlog_core PUBLIC wininet shell32)
endif()

# CLI
add_executable(fastlog src/main.cpp src/cli/report.cpp src/cli/follow.cpp src/cli/remote.cpp src/cli/serve.cpp)
target_link_libraries(fastlog PRIVATE fastlog_core)

# GUI: own software renderer, no toolkit. fonts are compiled in (tools/fontgen.cpp)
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

# cmake --install
install(TARGETS fastlog fastlog-gui DESTINATION bin)
if(UNIX AND NOT APPLE)
    # menu entry + icon
    install(FILES assets/fastlog.desktop DESTINATION share/applications)
    install(FILES assets/fastlog.png DESTINATION share/icons/hicolor/256x256/apps)
endif()

# tests live outside the repo, picked up if tests/tests.cmake exists
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/tests.cmake")
    include("${CMAKE_CURRENT_SOURCE_DIR}/tests/tests.cmake")
endif()
