# SPDX-License-Identifier: GPL-3.0-or-later
# Only the GoPro VC-5 decoder and its shared C sources. No DNG SDK, encoder or XMP.
enable_language(C)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
include(FetchContent)
set(rev 446c736a38fb14f51343605c0780d347dc602f89)
set(archive "${CMAKE_SOURCE_DIR}/.cache/vcpkg/downloads/Yaiv-gpr-${rev}.tar.gz")
if(NOT EXISTS "${archive}")
    set(archive "https://codeload.github.com/gopro/gpr/tar.gz/${rev}")
endif()
FetchContent_Declare(yaiv_gpr URL "${archive}"
    URL_HASH SHA256=ddb09f4910f07f43e7d93dbda41d20a6af572be5ac7032052f2fa24b33aeeb0c
    SOURCE_SUBDIR yaiv_no_upstream_targets)
FetchContent_MakeAvailable(yaiv_gpr)
set(lib "${yaiv_gpr_SOURCE_DIR}/source/lib")
file(GLOB vc5_sources "${lib}/vc5_common/*.c" "${lib}/vc5_decoder/*.c" "${lib}/common/private/*.c")
add_library(yaiv_vc5 STATIC ${vc5_sources} adapter.c)
target_include_directories(yaiv_vc5 PRIVATE "${lib}/vc5_decoder" "${lib}/vc5_common"
    "${lib}/common/private" "${lib}/common/public")
target_compile_definitions(yaiv_vc5 PRIVATE _CRT_SECURE_NO_WARNINGS NDEBUG)
if(MSVC)
    target_compile_options(yaiv_vc5 PRIVATE /wd4244 /wd4267 /wd4100 /wd4189 /wd4702 /wd4127 /wd4459 /wd4456 /wd4389)
endif()
add_executable(Yaiv.Gpr worker.cpp)
target_link_libraries(Yaiv.Gpr PRIVATE yaiv_vc5)
configure_file("${yaiv_gpr_SOURCE_DIR}/LICENSE-MIT" "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/gopro-vc5.txt" COPYONLY)
