# Yaiv.Native.dll — Windows only. C ABI: include/yaiv_native.h
# SPDX-License-Identifier: GPL-3.0-or-later

if(NOT WIN32)
    message(FATAL_ERROR "Yaiv.Native is a Windows-only DLL")
endif()

add_library(Yaiv.Native SHARED
    include/yaiv_native.h
    src/abi_types.h
    src/native_abi.cpp
    src/native_cache_abi.cpp
    src/native_anim_abi.cpp
    src/native_render_abi.cpp
    src/platform_decoders.h
    src/platform_decoders_win.cpp
    src/wic/com_init.h
    src/wic/wic_decoder.h
    src/wic/wic_decoder.cpp
    src/raw/raw_decoder.h
    src/raw/raw_decoder.cpp
    src/svg/svg_decoder.h
    src/svg/svg_decoder.cpp
    src/render/render_backend.h
    src/render/d3d11_shaders.h
    src/render/d3d11_backend.cpp
    src/Yaiv.Native.rc
)

target_include_directories(Yaiv.Native
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(Yaiv.Native PRIVATE YAIV_NATIVE_BUILD)
# Phase 3A: Direct3D 11 / DXGI renderer (runtime HLSL compile via d3dcompiler_47),
# Direct2D SVG, QueryDisplayConfig / MonitorFromWindow (user32), SHCreateMemStream.
target_link_libraries(Yaiv.Native PRIVATE Yaiv::Core windowscodecs ole32 d3d11 dxgi d3dcompiler d2d1 shlwapi user32)

set_target_properties(Yaiv.Native PROPERTIES
    OUTPUT_NAME "Yaiv.Native"
    PREFIX ""
)
