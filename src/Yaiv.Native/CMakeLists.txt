# Yaiv.Native.dll — Windows only. C ABI: include/yaiv_native.h
# SPDX-License-Identifier: GPL-3.0-or-later

if(NOT WIN32)
    message(FATAL_ERROR "Yaiv.Native is a Windows-only DLL")
endif()

add_library(Yaiv.Native SHARED
    include/yaiv_native.h
    src/abi_types.h
    src/native_abi.cpp
    src/native_clipboard.cpp
    src/native_cache_abi.cpp
    src/native_anim_abi.cpp
    src/live_bounce.cpp
    src/live_surface.cpp
    src/animation_stream.cpp
    src/native_render_abi.cpp
    src/platform_decoders.h
    src/platform_decoders_win.cpp
    src/wic/com_init.h
    src/wic/wic_decoder.h
    src/wic/wic_decoder.cpp
    src/raw/raw_decoder.h
    src/raw/raw_decoder.cpp
    src/raw/spp_develop.cpp
    src/svg/svg_decoder.h
    src/svg/svg_decoder.cpp
    src/render/render_backend.h
    src/render/d3d11_shaders.h
    src/render/d3d11_backend.cpp
    src/Yaiv.Native.rc
    # Phase 3B: ICC colour management + vcpkg static codecs (each file compiles
    # to nothing unless its YAIV_HAVE_* macro is defined below) + PSD / PSB.
    src/color/icc_transform.h
    src/color/icc_transform.cpp
    src/codecs/codec_common.h
    src/codecs/codec_common.cpp
    src/codecs/gzip_reader.h
    src/codecs/gzip_reader.cpp
    src/codecs/extended_decoder.h
    src/codecs/extended_decoder.cpp
    src/codecs/texture_decoder.cpp
    src/codecs/jpeg_decoder.h
    src/codecs/jpeg_decoder.cpp
    src/codecs/png_decoder.h
    src/codecs/png_decoder.cpp
    src/codecs/tiff_decoder.h
    src/codecs/tiff_decoder.cpp
    src/codecs/webp_decoder.h
    src/codecs/webp_decoder.cpp
    src/codecs/jxl_decoder.h
    src/codecs/jxl_decoder.cpp
    src/codecs/avif_decoder.h
    src/codecs/avif_decoder.cpp
    src/codecs/avif_pq_yuv.h
    src/codecs/heif_decoder.h
    src/codecs/heif_decoder.cpp
    src/codecs/fits_decoder.h
    src/codecs/fits_decoder.cpp
    src/codecs/astro_pixels.h
    src/codecs/phase11_decoders.h
    src/codecs/linear_scene.h
    src/codecs/radiance_decoder.cpp
    src/codecs/exr_decoder.cpp
    src/codecs/jpeg2000_decoder.cpp
    src/codecs/xisf_decoder.cpp
    src/codecs/psd_native_decoder.h
    src/codecs/psd_native_decoder.cpp
    # Phase 5: secondary editor — C ABI, export encoders (same YAIV_HAVE_* switches
    # as the decoders), atomic file replacement, DirectWrite text annotations.
    src/native_edit_abi.cpp
    src/edit/atomic_file.h
    src/edit/atomic_file.cpp
    src/edit/edit_encoders.h
    src/edit/edit_encoders.cpp
    src/edit/text_rasterizer.h
    src/edit/text_rasterizer.cpp
    # Phase 6: thumbnail gallery — disk thumbnail cache / fast thumbnail decode,
    # gallery card model, folder picker, variable-capsule batch rename.
    src/native_thumb_abi.cpp
    src/native_gallery_abi.cpp
)

target_include_directories(Yaiv.Native
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(Yaiv.Native PRIVATE YAIV_NATIVE_BUILD)
# Never execute a target binary on a cross-compiling host.
if(NOT CMAKE_CROSSCOMPILING)
    add_executable(yaiv_compile_shaders tools/compile_shaders.cpp)
    set_property(SOURCE tools/compile_shaders.cpp APPEND PROPERTY OBJECT_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/render/d3d11_shaders.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/render/shader_compiler.h")
    target_include_directories(yaiv_compile_shaders PRIVATE src)
    target_link_libraries(yaiv_compile_shaders PRIVATE d3dcompiler)
    set(shader_header "${CMAKE_CURRENT_BINARY_DIR}/yaiv_shaders.generated.h")
    add_custom_command(OUTPUT "${shader_header}"
        COMMAND yaiv_compile_shaders yaiv_shaders.generated.h
        DEPENDS yaiv_compile_shaders src/render/d3d11_shaders.h src/render/shader_compiler.h
        VERBATIM)
    set_property(SOURCE src/render/d3d11_backend.cpp APPEND PROPERTY OBJECT_DEPENDS "${shader_header}")
    target_sources(Yaiv.Native PRIVATE "${shader_header}")
    target_include_directories(Yaiv.Native PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_EMBED_SHADERS=1)
endif()
# Direct3D 11 / DXGI renderer (local compiler fallback via d3dcompiler_47),
# Direct2D SVG, QueryDisplayConfig / MonitorFromWindow (user32), SHCreateMemStream.
target_link_libraries(Yaiv.Native PRIVATE Yaiv::Core windowscodecs ole32 d3d11 dxgi d3dcompiler dcomp d2d1 shlwapi user32 mscms)
# Phase 5: DirectWrite text annotations (rendered through Direct2D into WIC bitmaps).
target_link_libraries(Yaiv.Native PRIVATE dwrite mfplat mfreadwrite mfuuid)
if(MSVC)
    target_link_libraries(Yaiv.Native PRIVATE delayimp)
    target_link_options(Yaiv.Native PRIVATE /DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll)
endif()
# Phase 6: IFileOpenDialog folder picker (SHCreateItemFromParsingName, CLSID_FileOpenDialog).
target_link_libraries(Yaiv.Native PRIVATE shell32 uuid)

# Phase 3B: Optional vcpkg static codec & ICC libraries (x64-windows-static).
# Every library is detected via QUIET find_package / find_library and exposed as a
# YAIV_HAVE_* compile definition so builds without vcpkg (e.g. MinGW static checks)
# keep working seamlessly.
option(YAIV_REQUIRE_RELEASE_CODECS "Require all codecs and features used by the Windows distribution" OFF)
set(_yaiv_codecs_enabled "")

find_package(GIF QUIET)
if(TARGET GIF::GIF)
    target_link_libraries(Yaiv.Native PRIVATE GIF::GIF)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_GIFLIB=1)
    list(APPEND _yaiv_codecs_enabled "GIFLIB")
endif()

find_package(libjpeg-turbo CONFIG QUIET)
if(TARGET libjpeg-turbo::turbojpeg-static)
    target_link_libraries(Yaiv.Native PRIVATE libjpeg-turbo::turbojpeg-static)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_TURBOJPEG=1)
    list(APPEND _yaiv_codecs_enabled "TURBOJPEG")
elseif(TARGET libjpeg-turbo::turbojpeg)
    target_link_libraries(Yaiv.Native PRIVATE libjpeg-turbo::turbojpeg)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_TURBOJPEG=1)
    list(APPEND _yaiv_codecs_enabled "TURBOJPEG")
endif()

find_package(directxtex CONFIG QUIET)
if(TARGET Microsoft::DirectXTex)
    target_link_libraries(Yaiv.Native PRIVATE Microsoft::DirectXTex)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_DIRECTXTEX=1)
    list(APPEND _yaiv_codecs_enabled DIRECTXTEX)
endif()

find_package(ZLIB QUIET)
if(TARGET ZLIB::ZLIB)
    target_link_libraries(Yaiv.Native PRIVATE ZLIB::ZLIB)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_GZIP=1)
    list(APPEND _yaiv_codecs_enabled GZIP)
endif()

find_package(libraw CONFIG QUIET)
if(MSVC AND TARGET libraw::raw_r)
    add_subdirectory(gpr)
    add_dependencies(Yaiv.Native Yaiv.Gpr)
    target_sources(Yaiv.Native PRIVATE src/raw/gpr.cpp)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_GPR=1)
    list(APPEND _yaiv_codecs_enabled GPR)
endif()
if(TARGET libraw::raw_r)
    target_link_libraries(Yaiv.Native PRIVATE libraw::raw_r)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_LIBRAW=1 LIBRAW_NODLL)
    # The Windows reader build already verifies the matching LibRaw source.
    # Supply the complete AHD translation unit before the static archive so
    # the linker does not pull its serial counterpart. Other builds and
    # Shell providers keep the regular vcpkg implementation.
    set(YAIV_LIBRAW_SOURCE "" CACHE PATH "Verified LibRaw 0.22.3 sources")
    if(MSVC AND YAIV_LIBRAW_SOURCE AND libraw_VERSION VERSION_EQUAL "0.22.3")
        include("${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/dng/ahd.cmake")
        yaiv_ahd_kernels("${YAIV_LIBRAW_SOURCE}")
        set(ahdUnits "${CMAKE_CURRENT_BINARY_DIR}/ahd_demosaic.cpp" src/raw/dng_ahd.cpp)
        target_sources(Yaiv.Native PRIVATE ${ahdUnits})
        set_source_files_properties(${ahdUnits} PROPERTIES
            INCLUDE_DIRECTORIES "${YAIV_LIBRAW_SOURCE}"
            COMPILE_DEFINITIONS "YAIV_MAIN_RAW_AHD=1")
        message(STATUS "Camera RAW: using bounded AHD tile workers")
    endif()
    list(APPEND _yaiv_codecs_enabled "LIBRAW")
    set(YAIV_DNG_READER_DLL "" CACHE FILEPATH "Optional x64 LibRaw/Adobe DNG SDK reader")
    if(YAIV_DNG_READER_DLL)
        configure_file("${YAIV_DNG_READER_DLL}" "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/Yaiv.Dng.dll" COPYONLY)
        target_compile_definitions(Yaiv.Native PRIVATE YAIV_DNG_READER=1)
    endif()
endif()

find_package(libavif CONFIG QUIET)
if(TARGET avif)
    target_link_libraries(Yaiv.Native PRIVATE avif)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_LIBAVIF=1)
    list(APPEND _yaiv_codecs_enabled "LIBAVIF")
endif()

find_package(libheif CONFIG QUIET)
if(TARGET heif)
    target_link_libraries(Yaiv.Native PRIVATE heif)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_LIBHEIF=1 LIBHEIF_STATIC_BUILD)
    list(APPEND _yaiv_codecs_enabled "LIBHEIF")
endif()

find_package(cfitsio CONFIG QUIET)
if(TARGET CFITSIO::cfitsio)
    target_link_libraries(Yaiv.Native PRIVATE CFITSIO::cfitsio)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_CFITSIO=1)
    list(APPEND _yaiv_codecs_enabled "CFITSIO")
endif()

find_package(OpenEXR CONFIG QUIET)
if(TARGET OpenEXR::OpenEXR)
    target_link_libraries(Yaiv.Native PRIVATE OpenEXR::OpenEXR)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_OPENEXR=1)
    list(APPEND _yaiv_codecs_enabled "OPENEXR")
endif()

find_package(OpenJPEG CONFIG QUIET)
if(TARGET openjp2)
    target_link_libraries(Yaiv.Native PRIVATE openjp2)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_OPENJPEG=1)
    list(APPEND _yaiv_codecs_enabled "OPENJPEG")
endif()

find_package(pugixml CONFIG QUIET)
# Complex SVG effects use a bounded external renderer. A minimal developer
# build may omit it, but distribution builds must include the locked worker.
if(MSVC AND TARGET pugixml::pugixml)
    find_program(YAIV_CARGO cargo)
    if(YAIV_CARGO)
        set(svg_src "${CMAKE_CURRENT_SOURCE_DIR}/svg-worker")
        set(svg_build "${CMAKE_BINARY_DIR}/svg-target")
        set(svg_bin "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/Yaiv.Svg.exe")
        set(svg_notice "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/resvg.txt")
        add_custom_command(OUTPUT "${svg_bin}" "${svg_notice}"
            COMMAND "${CMAKE_COMMAND}" -E env "RUSTFLAGS=-Ctarget-feature=+crt-static"
                "${YAIV_CARGO}" build --manifest-path "${svg_src}/Cargo.toml" --release --locked
                --target x86_64-pc-windows-msvc --target-dir "${svg_build}"
            COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File "${svg_src}/notices.ps1"
                -Cargo "${YAIV_CARGO}" -Output "${svg_notice}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${svg_build}/x86_64-pc-windows-msvc/release/yaiv-svg.exe" "${svg_bin}"
            DEPENDS svg-worker/Cargo.toml svg-worker/Cargo.lock svg-worker/main.rs svg-worker/notices.ps1
            VERBATIM)
        add_custom_target(Yaiv.Svg DEPENDS "${svg_bin}" "${svg_notice}")
    elseif(YAIV_REQUIRE_RELEASE_CODECS)
        message(FATAL_ERROR "The release SVG renderer requires Rust (cargo, stable MSVC x64).")
    endif()
endif()

if(TARGET Yaiv.Svg AND TARGET ZLIB::ZLIB)
    set(ps_src "${CMAKE_CURRENT_SOURCE_DIR}/ps-render")
    set(ps_build "${CMAKE_BINARY_DIR}/ps-target")
    set(ps_lib "${ps_build}/x86_64-pc-windows-msvc/release/yaiv_ps.lib")
    set(ps_notice "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/stet.txt")
    add_custom_command(OUTPUT "${ps_lib}" "${ps_notice}"
        COMMAND "${CMAKE_COMMAND}" -E env "RUSTFLAGS=-Ctarget-feature=+crt-static"
            "${YAIV_CARGO}" build --manifest-path "${ps_src}/Cargo.toml" --release --locked
            --target x86_64-pc-windows-msvc --target-dir "${ps_build}"
        COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File "${svg_src}/notices.ps1"
            -Cargo "${YAIV_CARGO}" -Root "${ps_src}" -Output "${ps_notice}"
        DEPENDS ps-render/Cargo.toml ps-render/Cargo.lock ps-render/lib.rs ps-render/paths.ps svg-worker/notices.ps1
        VERBATIM)
    add_executable(Yaiv.Vector src/vector/worker.cpp "${ps_lib}" "${ps_notice}")
    target_compile_definitions(Yaiv.Vector PRIVATE NOMINMAX UNICODE _UNICODE)
    target_link_libraries(Yaiv.Vector PRIVATE "${ps_lib}" ZLIB::ZLIB windowsapp gdiplus
        shlwapi ole32 crypt32 ntdll ws2_32 userenv bcrypt)
endif()

function(yaiv_enable_svg_text target)
    if(TARGET Yaiv.Vector)
        target_sources(${target} PRIVATE src/vector/document_decoder.cpp)
        add_dependencies(${target} Yaiv.Vector)
        target_compile_definitions(${target} PRIVATE YAIV_HAVE_VECTOR_DOCS=1)
    endif()
    if(TARGET Yaiv.Svg)
        target_sources(${target} PRIVATE src/svg/svg_effects.cpp)
        add_dependencies(${target} Yaiv.Svg)
        target_compile_definitions(${target} PRIVATE YAIV_HAVE_SVG_EFFECTS=1)
    endif()
    if(MSVC AND TARGET pugixml::pugixml)
        target_sources(${target} PRIVATE src/svg/svg_text.cpp)
        target_link_libraries(${target} PRIVATE pugixml::pugixml dwrite)
        target_compile_definitions(${target} PRIVATE YAIV_HAVE_SVG_TEXT=1)
    endif()
endfunction()
yaiv_enable_svg_text(Yaiv.Native)
find_package(lz4 CONFIG QUIET)
find_package(libdeflate CONFIG QUIET)
find_package(zstd CONFIG QUIET)
if(TARGET pugixml::pugixml AND TARGET lz4::lz4 AND TARGET libdeflate::libdeflate_static AND TARGET zstd::libzstd)
    target_link_libraries(Yaiv.Native PRIVATE pugixml::pugixml lz4::lz4 libdeflate::libdeflate_static zstd::libzstd crypt32)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_XISF=1)
    list(APPEND _yaiv_codecs_enabled "XISF")
endif()

find_package(TIFF QUIET)
if(TARGET TIFF::TIFF)
    target_link_libraries(Yaiv.Native PRIVATE TIFF::TIFF)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_LIBTIFF=1)
    list(APPEND _yaiv_codecs_enabled "LIBTIFF")
endif()

find_package(PNG QUIET)
if(TARGET PNG::PNG)
    target_link_libraries(Yaiv.Native PRIVATE PNG::PNG)
    if(TARGET libdeflate::libdeflate_static)
        target_link_libraries(Yaiv.Native PRIVATE libdeflate::libdeflate_static)
        target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_PNG_LIBDEFLATE=1)
    endif()
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_LIBPNG=1)
    list(APPEND _yaiv_codecs_enabled "LIBPNG")
endif()

find_package(WebP CONFIG QUIET)
if(TARGET WebP::webp AND TARGET WebP::webpdemux)
    target_link_libraries(Yaiv.Native PRIVATE WebP::webp WebP::webpdecoder WebP::webpdemux)
    if(TARGET WebP::libwebpmux)
        target_link_libraries(Yaiv.Native PRIVATE WebP::libwebpmux)
        # Phase 5: EXIF chunk of WebP exports.
        target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_LIBWEBPMUX=1)
    endif()
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_LIBWEBP=1)
    list(APPEND _yaiv_codecs_enabled "LIBWEBP")
endif()

find_package(lcms2 CONFIG QUIET)
if(TARGET lcms2::lcms2)
    target_link_libraries(Yaiv.Native PRIVATE lcms2::lcms2)
    target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_LCMS2=1)
    find_library(YAIV_LCMS2_FASTFLOAT_LIB NAMES lcms2_fast_float)
    if(YAIV_LCMS2_FASTFLOAT_LIB)
        target_link_libraries(Yaiv.Native PRIVATE "${YAIV_LCMS2_FASTFLOAT_LIB}")
        target_compile_definitions(Yaiv.Native PRIVATE YAIV_HAVE_LCMS2_FASTFLOAT=1)
    endif()
    list(APPEND _yaiv_codecs_enabled "LCMS2")
endif()

# A separate shell component keeps the Explorer decoder independent of WinUI,
# Direct3D, and the other image codecs. Reuse the application's JPEG path.
if(MSVC AND TARGET libjpeg-turbo::turbojpeg-static AND TARGET lcms2::lcms2)
    add_library(Yaiv.JpegThumbnail SHARED
        src/shell/jpeg_thumbnail_provider.cpp
        src/shell/jpeg_thumbnail_provider.def
        src/shell/progressive_jpeg_thumbnail.cpp
        src/codecs/jpeg_decoder.cpp
        src/codecs/codec_common.cpp
        src/color/icc_transform.cpp
    )
    target_include_directories(Yaiv.JpegThumbnail PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(Yaiv.JpegThumbnail PRIVATE YAIV_HAVE_TURBOJPEG=1 YAIV_HAVE_LCMS2=1)
    target_link_libraries(Yaiv.JpegThumbnail PRIVATE Yaiv::Core libjpeg-turbo::turbojpeg-static lcms2::lcms2 ole32 gdi32 uuid)
    if(YAIV_LCMS2_FASTFLOAT_LIB)
        target_link_libraries(Yaiv.JpegThumbnail PRIVATE "${YAIV_LCMS2_FASTFLOAT_LIB}")
        target_compile_definitions(Yaiv.JpegThumbnail PRIVATE YAIV_HAVE_LCMS2_FASTFLOAT=1)
    endif()
    set_target_properties(Yaiv.JpegThumbnail PROPERTIES PREFIX "")

    if(TARGET CFITSIO::cfitsio AND TARGET pugixml::pugixml AND TARGET lz4::lz4 AND
       TARGET libdeflate::libdeflate_static AND TARGET zstd::libzstd)
        add_library(Yaiv.AstroRawThumbnail SHARED
            src/shell/astro_raw_thumbnail_provider.cpp
            src/shell/stream_thumbnail_provider.cpp
            src/shell/jpeg_thumbnail_provider.def
            src/codecs/fits_decoder.cpp
            src/codecs/xisf_decoder.cpp
            src/codecs/jpeg_decoder.cpp
            src/codecs/codec_common.cpp
            src/color/icc_transform.cpp
        )
        if(TARGET ZLIB::ZLIB)
            target_sources(Yaiv.AstroRawThumbnail PRIVATE src/codecs/xisf_inflate.cpp)
            target_compile_definitions(Yaiv.AstroRawThumbnail PRIVATE YAIV_XISF_PARALLEL=1)
            target_link_libraries(Yaiv.AstroRawThumbnail PRIVATE ZLIB::ZLIB)
        endif()
        target_include_directories(Yaiv.AstroRawThumbnail PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_definitions(Yaiv.AstroRawThumbnail PRIVATE YAIV_SHELL_ASTRO=1 YAIV_HAVE_CFITSIO=1
            YAIV_HAVE_XISF=1 YAIV_HAVE_TURBOJPEG=1 YAIV_HAVE_LCMS2=1)
        target_link_libraries(Yaiv.AstroRawThumbnail PRIVATE Yaiv::Core CFITSIO::cfitsio pugixml::pugixml
            lz4::lz4 libdeflate::libdeflate_static zstd::libzstd libjpeg-turbo::turbojpeg-static
            lcms2::lcms2 crypt32 ole32 gdi32 uuid)
        if(YAIV_LCMS2_FASTFLOAT_LIB)
            target_link_libraries(Yaiv.AstroRawThumbnail PRIVATE "${YAIV_LCMS2_FASTFLOAT_LIB}")
            target_compile_definitions(Yaiv.AstroRawThumbnail PRIVATE YAIV_HAVE_LCMS2_FASTFLOAT=1)
        endif()
        set_target_properties(Yaiv.AstroRawThumbnail PROPERTIES PREFIX "")
    endif()
endif()

if(MSVC AND TARGET avif AND TARGET WebP::webpdecoder AND TARGET WebP::webpdemux AND TARGET lcms2::lcms2)
    add_library(Yaiv.AvifWebpThumbnail SHARED
        src/shell/avif_webp_thumbnail_provider.cpp
        src/shell/stream_thumbnail_provider.cpp
        src/shell/jpeg_thumbnail_provider.def
        src/codecs/avif_decoder.cpp
        src/codecs/webp_decoder.cpp
        src/codecs/codec_common.cpp
        src/color/icc_transform.cpp
    )
    target_include_directories(Yaiv.AvifWebpThumbnail PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(Yaiv.AvifWebpThumbnail PRIVATE YAIV_SHELL_AVIF_WEBP=1 YAIV_HAVE_LIBAVIF=1
        YAIV_HAVE_LIBWEBP=1 YAIV_HAVE_LCMS2=1)
    target_link_libraries(Yaiv.AvifWebpThumbnail PRIVATE Yaiv::Core avif WebP::webpdecoder WebP::webpdemux
        lcms2::lcms2 ole32 gdi32 uuid)
    if(YAIV_LCMS2_FASTFLOAT_LIB)
        target_link_libraries(Yaiv.AvifWebpThumbnail PRIVATE "${YAIV_LCMS2_FASTFLOAT_LIB}")
        target_compile_definitions(Yaiv.AvifWebpThumbnail PRIVATE YAIV_HAVE_LCMS2_FASTFLOAT=1)
    endif()
    set_target_properties(Yaiv.AvifWebpThumbnail PROPERTIES PREFIX "")
endif()

if(MSVC AND TARGET TIFF::TIFF AND TARGET lcms2::lcms2)
    add_library(Yaiv.TiffThumbnail SHARED
        src/shell/tiff_thumbnail_provider.cpp
        src/shell/stream_thumbnail_provider.cpp
        src/shell/jpeg_thumbnail_provider.def
    )
    target_include_directories(Yaiv.TiffThumbnail PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(Yaiv.TiffThumbnail PRIVATE Yaiv::Core TIFF::TIFF lcms2::lcms2 ole32 gdi32 uuid)
    set_target_properties(Yaiv.TiffThumbnail PROPERTIES PREFIX "")
endif()

if(MSVC AND TARGET libjpeg-turbo::turbojpeg-static AND TARGET lcms2::lcms2 AND TARGET ZLIB::ZLIB)
    add_library(Yaiv.PhotoshopThumbnail SHARED
        src/shell/photoshop_thumbnail_provider.cpp
        src/shell/stream_thumbnail_provider.cpp
        src/shell/jpeg_thumbnail_provider.def
        src/codecs/psd_native_decoder.cpp
        src/codecs/jpeg_decoder.cpp
        src/codecs/codec_common.cpp
        src/color/icc_transform.cpp
    )
    target_include_directories(Yaiv.PhotoshopThumbnail PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(Yaiv.PhotoshopThumbnail PRIVATE YAIV_HAVE_TURBOJPEG=1 YAIV_HAVE_LCMS2=1)
    target_link_libraries(Yaiv.PhotoshopThumbnail PRIVATE Yaiv::Core libjpeg-turbo::turbojpeg-static
        lcms2::lcms2 ole32 gdi32 uuid)
    if(YAIV_LCMS2_FASTFLOAT_LIB)
        target_link_libraries(Yaiv.PhotoshopThumbnail PRIVATE "${YAIV_LCMS2_FASTFLOAT_LIB}")
        target_compile_definitions(Yaiv.PhotoshopThumbnail PRIVATE YAIV_HAVE_LCMS2_FASTFLOAT=1)
    endif()
    set_target_properties(Yaiv.PhotoshopThumbnail PROPERTIES PREFIX "")
endif()

if(MSVC AND TARGET Yaiv.Gpr AND TARGET Microsoft::DirectXTex AND TARGET libjpeg-turbo::turbojpeg-static
   AND TARGET lcms2::lcms2 AND TARGET ZLIB::ZLIB)
    add_library(Yaiv.ExtendedThumbnail SHARED
        src/shell/extended_thumbnail_provider.cpp
        src/shell/stream_thumbnail_provider.cpp
        src/shell/jpeg_thumbnail_provider.def
        src/codecs/extended_decoder.cpp
        src/codecs/texture_decoder.cpp
        src/codecs/gzip_reader.cpp
        src/codecs/jpeg_decoder.cpp
        src/codecs/codec_common.cpp
        src/color/icc_transform.cpp
        src/svg/svg_decoder.cpp
        src/raw/gpr.cpp
    )
    if(TARGET OpenEXR::OpenEXR AND TARGET openjp2)
        target_sources(Yaiv.ExtendedThumbnail PRIVATE
            src/codecs/exr_decoder.cpp src/codecs/jpeg2000_decoder.cpp src/codecs/radiance_decoder.cpp)
        target_compile_definitions(Yaiv.ExtendedThumbnail PRIVATE YAIV_HAVE_OPENEXR=1 YAIV_HAVE_OPENJPEG=1)
        target_link_libraries(Yaiv.ExtendedThumbnail PRIVATE OpenEXR::OpenEXR openjp2)
    endif()
    yaiv_enable_svg_text(Yaiv.ExtendedThumbnail)
    add_dependencies(Yaiv.ExtendedThumbnail Yaiv.Gpr)
    target_include_directories(Yaiv.ExtendedThumbnail PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(Yaiv.ExtendedThumbnail PRIVATE YAIV_SHELL_EXTENDED=1 YAIV_HAVE_DIRECTXTEX=1
        YAIV_HAVE_TURBOJPEG=1 YAIV_HAVE_LCMS2=1 YAIV_HAVE_GZIP=1 LIBRAW_NODLL)
    target_link_libraries(Yaiv.ExtendedThumbnail PRIVATE Yaiv::Core Microsoft::DirectXTex libraw::raw_r
        libjpeg-turbo::turbojpeg-static lcms2::lcms2 ZLIB::ZLIB d2d1 d3d11 dxguid shlwapi ole32 gdi32 uuid)
    if(YAIV_LCMS2_FASTFLOAT_LIB)
        target_link_libraries(Yaiv.ExtendedThumbnail PRIVATE "${YAIV_LCMS2_FASTFLOAT_LIB}")
        target_compile_definitions(Yaiv.ExtendedThumbnail PRIVATE YAIV_HAVE_LCMS2_FASTFLOAT=1)
    endif()
    set_target_properties(Yaiv.ExtendedThumbnail PROPERTIES PREFIX "")
endif()

option(YAIV_BUILD_PNG_THUMBNAIL "Build the isolated PNG thumbnail provider in development builds" OFF)
if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64" AND TARGET PNG::PNG AND
   (YAIV_REQUIRE_RELEASE_CODECS OR YAIV_BUILD_PNG_THUMBNAIL))
    add_subdirectory(png-thumbnail)
endif()

# libjxl ships pkg-config files rather than CMake config targets in vcpkg.
find_path(YAIV_JXL_INCLUDE_DIR NAMES jxl/decode.h)
find_library(YAIV_JXL_LIB NAMES jxl)
find_library(YAIV_JXL_CMS_LIB NAMES jxl_cms)
find_library(YAIV_JXL_THREADS_LIB NAMES jxl_threads)
find_library(YAIV_HWY_LIB NAMES hwy)
find_library(YAIV_BROTLIDEC_LIB NAMES brotlidec)
find_library(YAIV_BROTLIENC_LIB NAMES brotlienc)
find_library(YAIV_BROTLICOMMON_LIB NAMES brotlicommon)
if(YAIV_JXL_INCLUDE_DIR AND YAIV_JXL_LIB AND YAIV_JXL_CMS_LIB AND YAIV_JXL_THREADS_LIB AND YAIV_HWY_LIB AND YAIV_BROTLIDEC_LIB AND YAIV_BROTLICOMMON_LIB)
    target_include_directories(Yaiv.Native PRIVATE "${YAIV_JXL_INCLUDE_DIR}")
    target_link_libraries(Yaiv.Native PRIVATE
        "${YAIV_JXL_LIB}"
        "${YAIV_JXL_CMS_LIB}"
        "${YAIV_JXL_THREADS_LIB}"
        "${YAIV_HWY_LIB}"
        "${YAIV_BROTLIDEC_LIB}"
        "${YAIV_BROTLICOMMON_LIB}"
    )
    if(YAIV_BROTLIENC_LIB)
        target_link_libraries(Yaiv.Native PRIVATE "${YAIV_BROTLIENC_LIB}")
    endif()
    target_compile_definitions(Yaiv.Native PRIVATE
        YAIV_HAVE_LIBJXL=1
        JXL_STATIC_DEFINE
        JXL_THREADS_STATIC_DEFINE
        JXL_CMS_STATIC_DEFINE
    )
    list(APPEND _yaiv_codecs_enabled "LIBJXL")
endif()

if(_yaiv_codecs_enabled)
    string(JOIN ", " _yaiv_codecs_str ${_yaiv_codecs_enabled})
    message(STATUS "Yaiv.Native vcpkg codecs enabled: ${_yaiv_codecs_str}")
else()
    message(STATUS "Yaiv.Native vcpkg codecs enabled: (none - WIC/D2D baseline)")
endif()

if(YAIV_REQUIRE_RELEASE_CODECS)
    set(_yaiv_missing GPR DIRECTXTEX GZIP TURBOJPEG GIFLIB LIBRAW LIBAVIF LIBHEIF CFITSIO LIBTIFF LIBPNG LIBWEBP LCMS2 LIBJXL OPENEXR OPENJPEG XISF)
    foreach(_yaiv_codec IN LISTS _yaiv_codecs_enabled)
        list(REMOVE_ITEM _yaiv_missing "${_yaiv_codec}")
    endforeach()
    if(NOT EXISTS "${libraw_DIR}/x3f-enabled")
        list(APPEND _yaiv_missing "LibRaw X3F (reinstall the manifest with the project overlay)")
    endif()
    if(NOT TARGET WebP::libwebpmux)
        list(APPEND _yaiv_missing "WebP mux")
    endif()
    if(NOT YAIV_LCMS2_FASTFLOAT_LIB)
        list(APPEND _yaiv_missing "lcms2 fastfloat")
    endif()
    if(NOT TARGET Yaiv.JpegThumbnail OR NOT TARGET Yaiv.AstroRawThumbnail OR NOT TARGET Yaiv.AvifWebpThumbnail OR
       NOT TARGET Yaiv.PngThumbnail OR NOT TARGET Yaiv.TiffThumbnail OR NOT TARGET Yaiv.PhotoshopThumbnail OR NOT TARGET Yaiv.ExtendedThumbnail)
        list(APPEND _yaiv_missing "Explorer thumbnail providers")
    endif()
    if(_yaiv_missing)
        string(JOIN ", " _yaiv_missing_list ${_yaiv_missing})
        message(FATAL_ERROR "Missing release codecs or features: ${_yaiv_missing_list}. Install the vcpkg manifest using x64-windows-static (see README.md).")
    endif()
endif()

set_target_properties(Yaiv.Native PROPERTIES
    OUTPUT_NAME "Yaiv.Native"
    PREFIX ""
)
