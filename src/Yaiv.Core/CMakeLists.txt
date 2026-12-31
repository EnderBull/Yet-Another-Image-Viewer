# Yaiv.Core — cross-platform C++20 core with optional PSD ZIP support.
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
    # Phase 3B: shared pixel packing, JPEG metadata + Ultra HDR gain maps,
    # PSD / PSB composite reader, FITS Auto-STF / debayer math
    src/pixel_pack.cpp
    src/jpeg_metadata.cpp
    src/gainmap.cpp
    src/heif_gainmap.cpp
    src/psd_decoder.cpp
    src/fits_stretch.cpp
    src/icc_profile.cpp
    src/raw_tone_match.cpp
    # Phase 4: info drawer metadata (EXIF / FITS header / container colour facts),
    # RGB + luma histogram, Dock filmstrip magnification layout
    src/exif_reader.cpp
    src/fits_metadata.cpp
    src/image_metadata.cpp
    src/histogram.cpp
    src/dock_layout.cpp
    # Phase 5: secondary editor — edit model / undo history, linear float HDR
    # edit pipeline, Ultra HDR gain map encoding, save policy, EXIF preservation, BMP
    src/edit_model.cpp
    src/edit_history.cpp
    src/edit_pipeline.cpp
    src/gainmap_encode.cpp
    src/save_policy.cpp
    src/exif_preserve.cpp
    src/bmp_encoder.cpp
    # Phase 6: thumbnail gallery — format badges / RAW+JPG pairing / format groups,
    # on-disk thumbnail cache + compact thumbnail blocks, variable-capsule batch rename
    src/gallery_model.cpp
    src/thumb_disk_cache.cpp
    src/thumb_blob.cpp
    src/batch_rename.cpp
)

target_include_directories(Yaiv.Core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

find_package(Threads REQUIRED)
target_link_libraries(Yaiv.Core PUBLIC Threads::Threads)
find_package(ZLIB QUIET)
if(TARGET ZLIB::ZLIB)
    target_link_libraries(Yaiv.Core PRIVATE ZLIB::ZLIB)
    target_compile_definitions(Yaiv.Core PUBLIC YAIV_HAVE_PSD_ZLIB=1)
endif()

target_compile_features(Yaiv.Core PUBLIC cxx_std_20)
set_target_properties(Yaiv.Core PROPERTIES OUTPUT_NAME yaiv_core)
add_library(Yaiv::Core ALIAS Yaiv.Core)
