# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.24)
project(YaivDng LANGUAGES CXX)
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
set(CMAKE_CXX_STANDARD 17)
set(raw "${INPUT}/LibRaw-0.22.3")
set(dng "${INPUT}/dng_sdk_1_7_1/dng_sdk/source")
file(READ "${raw}/Makefile.dist" make)
string(FIND "${make}" "LIB_OBJECTS=" begin)
string(FIND "${make}" "LIB_MT_OBJECTS=" end)
math(EXPR count "${end} - ${begin}")
string(SUBSTRING "${make}" ${begin} ${count} objects)
string(REGEX MATCHALL "object/[A-Za-z_0-9]+[.]o" names "${objects}")
foreach(obj IN LISTS names)
    get_filename_component(name "${obj}" NAME_WE)
    file(GLOB_RECURSE unit "${raw}/src/${name}.cpp")
    list(APPEND units ${unit})
endforeach()
# The stock serial AHD loop only polls once per entire row of tiles. Keep
# LibRaw's existing cancellation cleanup, but check at each tile boundary.
set(ahdSource "${raw}/src/demosaic/ahd_demosaic.cpp")
file(READ "${ahdSource}" ahd)
set(firstStep "ahd_interpolate_green_h_and_v(top, left, rgb);")
string(FIND "${ahd}" "${firstStep}" ahdOffset)
if(ahdOffset LESS 0)
    message(FATAL_ERROR "Unexpected LibRaw AHD loop")
endif()
string(REPLACE "../../internal/dcraw_defs.h" "internal/dcraw_defs.h" ahd "${ahd}")
string(REPLACE "${firstStep}" [=[
            if (left > 2 && callbacks.progress_cb &&
                callbacks.progress_cb(callbacks.progresscb_data, LIBRAW_PROGRESS_INTERPOLATE,
                                      top - 2, height - 7)) {
                terminate_flag = 1;
                break;
            }
            ahd_interpolate_green_h_and_v(top, left, rgb);]=] ahd "${ahd}")
file(CONFIGURE OUTPUT ahd_demosaic.cpp CONTENT "${ahd}" @ONLY)
list(REMOVE_ITEM units "${ahdSource}")
list(APPEND units "${CMAKE_CURRENT_BINARY_DIR}/ahd_demosaic.cpp")
file(GLOB sdk "${dng}/*.cpp")
list(REMOVE_ITEM sdk "${dng}/dng_validate.cpp")
# This reader needs neither XMP sidecar handling nor metadata editing.
# Adapt only the build-tree copy to the vcpkg libjxl color profile API.
file(READ "${dng}/dng_jxl.cpp" jxl)
string(REPLACE "if (includeXMP && metadata->GetXMP ())" "#if qDNGUseXMP\n\t\tif (includeXMP && metadata->GetXMP ())" jxl "${jxl}")
string(REPLACE "} // xmp" "} // xmp\n#endif" jxl "${jxl}")
string(REGEX REPLACE "(JxlDecoderGet(ColorAsEncodedProfile|ICCProfileSize|ColorAsICCProfile)[ \t\n]*[(]dec,)[ \t\n]*&format," "\\1" jxl "${jxl}")
list(REMOVE_ITEM sdk "${dng}/dng_xmp_sdk.cpp" "${dng}/dng_update_meta.cpp")
string(FIND "${jxl}" "void dng_jxl_decoder::ProcessXMPBox" start)
string(FIND "${jxl}" "void dng_jxl_decoder::ProcessBox" end)
if(start LESS 0 OR end LESS_EQUAL start)
    message(FATAL_ERROR "Unexpected SDK source layout")
endif()
string(SUBSTRING "${jxl}" 0 ${start} prefix)
string(SUBSTRING "${jxl}" ${end} -1 suffix)
set(jxl "${prefix}void dng_jxl_decoder::ProcessXMPBox(dng_host&, const std::vector<uint8>&) {}\n\n${suffix}")
file(CONFIGURE OUTPUT dng_jxl.cpp CONTENT "${jxl}" @ONLY)
list(REMOVE_ITEM sdk "${dng}/dng_jxl.cpp")
add_library(Yaiv.Dng SHARED ${units} ${sdk} "${CMAKE_CURRENT_BINARY_DIR}/dng_jxl.cpp"
    ../../src/Yaiv.Native/src/raw/dng_sdk_reader.cpp)
target_include_directories(Yaiv.Dng PRIVATE "${raw}" "${dng}" "${DEPS}/include")
target_compile_definitions(Yaiv.Dng PRIVATE YAIV_DNG_CONCURRENT=1 USE_DNGSDK LIBRAW_NODLL USE_JPEG USE_JPEG8 USE_ZLIB
    qWinOS=1 qMacOS=0 qDNGUseStdInt=1 qDNGUseXMP=0 qDNGUseLibJPEG=1 qDNGXMPFiles=0 qDNGXMPDocOps=0
    qDNGThreadSafe=1 qDNGUseLibJXL=1 _CRT_SECURE_NO_WARNINGS NOMINMAX JXL_STATIC_DEFINE JXL_THREADS_STATIC_DEFINE)
target_compile_options(Yaiv.Dng PRIVATE /bigobj /utf-8 /Gy /wd4996)
target_link_directories(Yaiv.Dng PRIVATE "${DEPS}/lib")
target_link_libraries(Yaiv.Dng PRIVATE jpeg libzs jxl jxl_threads jxl_cms hwy brotlicommon brotlienc brotlidec lcms2)
