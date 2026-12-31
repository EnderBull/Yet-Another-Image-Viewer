# SPDX-License-Identifier: GPL-3.0-or-later
# Keep the pinned LibRaw 0.22.3 kernels intact. Only the last function
# (tile scheduling) comes from our shared implementation.
function(yaiv_ahd_kernels raw)
    set(ahdSource "${raw}/src/demosaic/ahd_demosaic.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ahdSource}")
    file(READ "${ahdSource}" ahd)
    string(FIND "${ahd}" "void LibRaw::ahd_interpolate()" ahdOffset)
    if(ahdOffset LESS 0 OR NOT ahd MATCHES "throw LIBRAW_EXCEPTION_CANCELLED_BY_CALLBACK;[ \t\r\n]*}[ \t\r\n]*$")
        message(FATAL_ERROR "Unexpected LibRaw AHD loop")
    endif()
    string(SUBSTRING "${ahd}" 0 ${ahdOffset} ahd)
    string(REPLACE "../../internal/dcraw_defs.h" "internal/dcraw_defs.h" ahd "${ahd}")
    file(CONFIGURE OUTPUT ahd_demosaic.cpp CONTENT "${ahd}" @ONLY)
endfunction()
