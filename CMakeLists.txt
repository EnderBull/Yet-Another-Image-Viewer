# 盯帧 | Yet Another Image Viewer — root CMake build
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Targets:
#   Yaiv.Core    – pure C++20 static library (cross-platform, no Win32 dependency)
#   Yaiv.Native  – C++20 DLL exposing the C ABI in yaiv_native.h (Windows only)
#   tests        – zero-dependency CTest unit tests (cross-platform)
#
# Linux (Debian VM):  cmake -S . -B .cache/linux-build -G Ninja && cmake --build .cache/linux-build && ctest --test-dir .cache/linux-build
# Windows:            scripts/build-windows.ps1

cmake_minimum_required(VERSION 3.21)

project(Yaiv
    VERSION 0.1.0
    DESCRIPTION "Yet Another Image Viewer native core"
    LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(YAIV_BUILD_TESTS "Build the cross-platform unit tests" ON)
if(WIN32)
    option(YAIV_BUILD_NATIVE "Build Yaiv.Native.dll (Windows only)" ON)
else()
    set(YAIV_BUILD_NATIVE OFF)
endif()

# All runtime artifacts (DLL / test executables) land in <build>/bin so the
# C# project can pick Yaiv.Native.dll up from a single well-known location.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

if(MSVC)
    # Static CRT: Yaiv.Native.dll must not depend on a separately installed VC++ redistributable.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_compile_options(/W4 /permissive- /utf-8 /Zc:__cplusplus /EHsc /MP)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
else()
    add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)
endif()

add_subdirectory(src/Yaiv.Core)

if(YAIV_BUILD_NATIVE)
    add_subdirectory(src/Yaiv.Native)
endif()

if(YAIV_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
