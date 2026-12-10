# SPDX-License-Identifier: GPL-3.0-or-later

# The libpng filter object uses internal declarations. Its source must match
# the vcpkg libpng that supplies the rest of the decoder.
if(NOT PNG_VERSION_STRING VERSION_EQUAL "1.6.59")
    message(FATAL_ERROR "The PNG thumbnail filter source must match libpng 1.6.59 (found ${PNG_VERSION_STRING}).")
endif()

set(CMAKE_TRY_COMPILE_CONFIGURATION Release)
enable_language(C)
include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

set(_cache "${CMAKE_SOURCE_DIR}/.cache/vcpkg/downloads")
set(_zlib_url "https://codeload.github.com/zlib-ng/zlib-ng/tar.gz/refs/tags/2.3.3")
set(_png_url "https://codeload.github.com/pnggroup/libpng/tar.gz/refs/tags/v1.6.59")
if(EXISTS "${_cache}/zlib-ng-zlib-ng-2.3.3.tar.gz")
    set(_zlib_url "${_cache}/zlib-ng-zlib-ng-2.3.3.tar.gz")
endif()
if(EXISTS "${_cache}/pnggroup-libpng-v1.6.59.tar.gz")
    set(_png_url "${_cache}/pnggroup-libpng-v1.6.59.tar.gz")
endif()

FetchContent_Declare(yaiv_png_zlib
    URL "${_zlib_url}"
    URL_HASH SHA512=e2057c764f1d5aaee738edee7e977182c5b097e3c95489dcd8de813f237d92a05daaa86d68d44b331d9fec5d1802586a8f6cfb658ba849874aaa14e72a8107f5
)
FetchContent_Declare(yaiv_png_filters
    URL "${_png_url}"
    URL_HASH SHA512=2d753e764846a0a75a10f2a00c6f4ae23d2ae37237c69d59d5e619da3f143d59f4ea9ce29c1fb39435df1cef77877c83b042a2275934c353a6603061da2d2dd9
    SOURCE_SUBDIR filter-source-only
)

# Build the zlib-compatible symbols only for this provider. The application,
# TIFF and other thumbnail DLLs keep the zlib selected by vcpkg.
get_property(_project_options DIRECTORY PROPERTY COMPILE_OPTIONS)
set_property(DIRECTORY PROPERTY COMPILE_OPTIONS "")
set(ZLIB_COMPAT ON)
set(ZLIB_ALIASES OFF)
set(BUILD_SHARED_LIBS OFF)
set(BUILD_TESTING OFF)
set(SKIP_INSTALL_ALL ON)
FetchContent_MakeAvailable(yaiv_png_zlib yaiv_png_filters)
set_property(DIRECTORY PROPERTY COMPILE_OPTIONS "${_project_options}")

add_library(yaiv_png_filters OBJECT "${yaiv_png_filters_SOURCE_DIR}/intel/filter_sse2_intrinsics.c")
target_include_directories(yaiv_png_filters PRIVATE "$<TARGET_PROPERTY:PNG::PNG,INTERFACE_INCLUDE_DIRECTORIES>")
target_compile_definitions(yaiv_png_filters PRIVATE PNG_INTEL_SSE_OPT=1 PNG_INTEL_SSE_IMPLEMENTATION=3)

add_library(Yaiv.PngThumbnail SHARED
    ../src/shell/png_thumbnail_provider.cpp
    ../src/shell/stream_thumbnail_provider.cpp
    ../src/shell/jpeg_thumbnail_provider.def
    $<TARGET_OBJECTS:yaiv_png_filters>
)
target_include_directories(Yaiv.PngThumbnail PRIVATE ../src
    "$<TARGET_PROPERTY:Yaiv::Core,INTERFACE_INCLUDE_DIRECTORIES>"
    "$<TARGET_PROPERTY:PNG::PNG,INTERFACE_INCLUDE_DIRECTORIES>")
# Link the archives without their stock zlib dependency. The explicitly linked
# filter object replaces the PNG archive's SSE2 object.
target_link_libraries(Yaiv.PngThumbnail PRIVATE "$<TARGET_FILE:Yaiv::Core>" "$<TARGET_FILE:PNG::PNG>"
    zlib-ng::zlibstatic ole32 gdi32 uuid)
set_target_properties(Yaiv.PngThumbnail PROPERTIES PREFIX "")
