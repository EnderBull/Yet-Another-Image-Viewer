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
    src/platform_decoders.h
    src/platform_decoders_win.cpp
    src/wic/com_init.h
    src/wic/wic_decoder.h
    src/wic/wic_decoder.cpp
    src/raw/raw_decoder.h
    src/raw/raw_decoder.cpp
    src/Yaiv.Native.rc
)

target_include_directories(Yaiv.Native
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(Yaiv.Native PRIVATE YAIV_NATIVE_BUILD)
target_link_libraries(Yaiv.Native PRIVATE Yaiv::Core windowscodecs ole32)

set_target_properties(Yaiv.Native PROPERTIES
    OUTPUT_NAME "Yaiv.Native"
    PREFIX ""
)
