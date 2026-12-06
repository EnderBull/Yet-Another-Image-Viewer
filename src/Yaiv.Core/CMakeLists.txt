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
    src/page_aligned_buffer.cpp
    src/memory_budget.cpp
    src/prefetch_cache.cpp
    src/prefetch_engine.cpp
    src/raw_preview_extractor.cpp
    # Phase 3A: HDR colour math, animation, container probes, renderer model
    src/color_transfer.cpp
    src/pixel_convert.cpp
    src/image_probe.cpp
    src/webp_container.cpp
    src/animation.cpp
    src/render_model.cpp
    src/svg_style_inliner.cpp
)

target_include_directories(Yaiv.Core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

find_package(Threads REQUIRED)
target_link_libraries(Yaiv.Core PUBLIC Threads::Threads)

target_compile_features(Yaiv.Core PUBLIC cxx_std_20)
set_target_properties(Yaiv.Core PROPERTIES OUTPUT_NAME yaiv_core)
add_library(Yaiv::Core ALIAS Yaiv.Core)
