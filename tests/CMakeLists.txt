# Cross-platform unit tests (no external test framework).
# SPDX-License-Identifier: GPL-3.0-or-later

# Optional launcher prepended to every test command. Needed when the build tree
# lives on a mount that drops the executable bit (e.g. the Debian VM's sshfs
# share of the Windows workspace):
#   -DYAIV_TEST_LAUNCHER=/lib64/ld-linux-x86-64.so.2
set(YAIV_TEST_LAUNCHER "" CACHE STRING "Command used to launch test executables (empty = run directly)")

add_executable(yaiv_core_tests core_tests.cpp)
target_link_libraries(yaiv_core_tests PRIVATE Yaiv::Core)
target_include_directories(yaiv_core_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME core_tests COMMAND ${YAIV_TEST_LAUNCHER} $<TARGET_FILE:yaiv_core_tests>)

# Phase 2: OS page buffers + memory budget, prefetch cache / engine, RAW previews.
foreach(name memory prefetch raw_preview)
    add_executable(yaiv_${name}_tests ${name}_tests.cpp)
    target_link_libraries(yaiv_${name}_tests PRIVATE Yaiv::Core)
    target_include_directories(yaiv_${name}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME ${name}_tests COMMAND ${YAIV_TEST_LAUNCHER} $<TARGET_FILE:yaiv_${name}_tests>)
endforeach()
set_tests_properties(prefetch_tests PROPERTIES TIMEOUT 300)

# Phase 3A: HDR colour math / tone mapping, animation compositing + player,
# container probes (PNG cICP, ICO, animated WebP), renderer model (shader spec).
foreach(name color animation container render_model svg_style)
    add_executable(yaiv_${name}_tests ${name}_tests.cpp)
    target_link_libraries(yaiv_${name}_tests PRIVATE Yaiv::Core)
    target_include_directories(yaiv_${name}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME ${name}_tests COMMAND ${YAIV_TEST_LAUNCHER} $<TARGET_FILE:yaiv_${name}_tests>)
endforeach()

# Exercise the real Windows renderer rather than the ABI test's fake vector decoder.
if(TARGET Yaiv.Native)
    if(TARGET yaiv_compile_shaders)
        add_test(NAME yaiv_shader_bytecode COMMAND yaiv_compile_shaders yaiv_shaders.generated.h --verify)
        set_tests_properties(yaiv_shader_bytecode PROPERTIES
            WORKING_DIRECTORY "${PROJECT_BINARY_DIR}/src/Yaiv.Native")
    endif()
    get_target_property(native_definitions Yaiv.Native COMPILE_DEFINITIONS)
    if("YAIV_HAVE_SVG_TEXT=1" IN_LIST native_definitions)
        add_executable(yaiv_svg_text_tests svg_text_tests.cpp)
        target_link_libraries(yaiv_svg_text_tests PRIVATE Yaiv.Native Yaiv::Core)
        if(TARGET Yaiv.Svg)
            target_compile_definitions(yaiv_svg_text_tests PRIVATE YAIV_HAVE_SVG_EFFECTS=1)
        endif()
        add_test(NAME svg_text_tests COMMAND ${YAIV_TEST_LAUNCHER} $<TARGET_FILE:yaiv_svg_text_tests>)
    endif()
endif()

# Phase 3B: shared pixel packing + container sniffing, PSD / PSB composite reader,
# JPEG metadata + Ultra HDR gain maps, FITS Auto-STF / debayer math.
foreach(name pixel_pack psd gainmap heif_gainmap fits_stretch raw_tone_match)
    add_executable(yaiv_${name}_tests ${name}_tests.cpp)
    target_link_libraries(yaiv_${name}_tests PRIVATE Yaiv::Core)
    target_include_directories(yaiv_${name}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME ${name}_tests COMMAND ${YAIV_TEST_LAUNCHER} $<TARGET_FILE:yaiv_${name}_tests>)
endforeach()

add_executable(yaiv_spp_develop_tests spp_develop_tests.cpp
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/raw/spp_develop.cpp)
target_link_libraries(yaiv_spp_develop_tests PRIVATE Yaiv::Core)
target_include_directories(yaiv_spp_develop_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src)
add_test(NAME spp_develop_tests COMMAND ${YAIV_TEST_LAUNCHER} $<TARGET_FILE:yaiv_spp_develop_tests>)

# Phase 4: folder sort orders + Remove, info drawer metadata (EXIF / FITS header /
# ICC names / JPEG XL header / container walkers), histogram, Dock filmstrip layout.
foreach(name browse metadata histogram dock_layout)
    add_executable(yaiv_${name}_tests ${name}_tests.cpp)
    target_link_libraries(yaiv_${name}_tests PRIVATE Yaiv::Core)
    target_include_directories(yaiv_${name}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME ${name}_tests COMMAND ${YAIV_TEST_LAUNCHER} $<TARGET_FILE:yaiv_${name}_tests>)
endforeach()

# Phase 5: secondary editor — linear float HDR edit pipeline + edit model geometry,
# undo / redo history, Ultra HDR gain map encoding (round trip through gainmap.h),
# save policy + EXIF preservation + BMP writer.
foreach(name edit_pipeline edit_history gainmap_encode save_policy_exif)
    add_executable(yaiv_${name}_tests ${name}_tests.cpp)
    target_link_libraries(yaiv_${name}_tests PRIVATE Yaiv::Core)
    target_include_directories(yaiv_${name}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME ${name}_tests COMMAND ${YAIV_TEST_LAUNCHER} $<TARGET_FILE:yaiv_${name}_tests>)
endforeach()

# Phase 6: thumbnail gallery — format badges / format sort / RAW+JPG pairing /
# format groups, on-disk thumbnail cache + compact thumbnail blocks, variable
# capsule batch rename (two-phase plan + rollback).
foreach(name gallery_model thumb_disk_cache batch_rename)
    add_executable(yaiv_${name}_tests ${name}_tests.cpp)
    target_link_libraries(yaiv_${name}_tests PRIVATE Yaiv::Core)
    target_include_directories(yaiv_${name}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME ${name}_tests COMMAND ${YAIV_TEST_LAUNCHER} $<TARGET_FILE:yaiv_${name}_tests>)
endforeach()

# The platform-neutral C ABI (the exact surface the C# app P/Invokes, incl. the
# v2 yaiv_cache_* and the v3 yaiv_anim_* / yaiv_renderer_* / sub-images)
# compiled statically together with fake decoders and a recording fake GPU
# backend. The WIC / SVG decoders and the D3D11 backend are not part of it.
add_executable(yaiv_native_abi_tests
    native_abi_tests.cpp
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/native_abi.cpp
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/native_cache_abi.cpp
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/native_anim_abi.cpp
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/animation_stream.cpp
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/native_render_abi.cpp
    # Phase 5: editor ABI + atomic writer + encoders (no codec library on Linux:
    # BMP only) + text rasteriser (no-op off Windows).
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/native_edit_abi.cpp
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/edit/atomic_file.cpp
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/edit/edit_encoders.cpp
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/edit/text_rasterizer.cpp
    # Phase 6: thumbnail cache / thumbnail decode, gallery model, batch rename
    # (folder picker: YAIV_E_UNSUPPORTED off Windows).
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/native_thumb_abi.cpp
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/native_gallery_abi.cpp
)
target_compile_definitions(yaiv_native_abi_tests PRIVATE YAIV_NATIVE_STATIC)
target_include_directories(yaiv_native_abi_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/include
    ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src
)
target_link_libraries(yaiv_native_abi_tests PRIVATE Yaiv::Core)
find_package(TIFF QUIET)
if(TARGET TIFF::TIFF)
    target_sources(yaiv_native_abi_tests PRIVATE
        ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/codecs/tiff_decoder.cpp
        ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/codecs/codec_common.cpp
        ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/color/icc_transform.cpp
    )
    target_compile_definitions(yaiv_native_abi_tests PRIVATE YAIV_HAVE_LIBTIFF=1)
    target_link_libraries(yaiv_native_abi_tests PRIVATE TIFF::TIFF)
endif()
if(WIN32)
    target_link_libraries(yaiv_native_abi_tests PRIVATE d2d1 dwrite windowscodecs ole32 shell32 uuid)
endif()
add_test(NAME native_abi_tests COMMAND ${YAIV_TEST_LAUNCHER} $<TARGET_FILE:yaiv_native_abi_tests>)

if(TARGET Yaiv.AstroRawThumbnail)
    find_package(libdeflate CONFIG QUIET)
    find_package(ZLIB QUIET)
    if(TARGET libdeflate::libdeflate_static AND TARGET ZLIB::ZLIB)
        add_executable(yaiv_xisf_inflate_tests xisf_inflate_tests.cpp
            ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src/codecs/xisf_inflate.cpp)
        target_include_directories(yaiv_xisf_inflate_tests PRIVATE ${PROJECT_SOURCE_DIR}/src/Yaiv.Native/src)
        target_link_libraries(yaiv_xisf_inflate_tests PRIVATE Yaiv::Core libdeflate::libdeflate_static ZLIB::ZLIB)
        add_test(NAME xisf_inflate_tests COMMAND ${YAIV_TEST_LAUNCHER} $<TARGET_FILE:yaiv_xisf_inflate_tests>)
    endif()
endif()
