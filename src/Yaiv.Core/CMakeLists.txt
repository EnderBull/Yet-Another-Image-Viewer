# Yaiv.Core — pure, cross-platform C++20 core (no Win32 / no external deps).
# SPDX-License-Identifier: GPL-3.0-or-later

add_library(Yaiv.Core STATIC
    src/utf8.cpp
    src/natural_sort.cpp
    src/extension_filter.cpp
    src/image_list.cpp
    src/directory_scanner.cpp
    src/viewport.cpp
    src/frame_buffer.cpp
    src/decoder_registry.cpp
)

target_include_directories(Yaiv.Core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_compile_features(Yaiv.Core PUBLIC cxx_std_20)
set_target_properties(Yaiv.Core PROPERTIES OUTPUT_NAME yaiv_core)
add_library(Yaiv::Core ALIAS Yaiv.Core)
