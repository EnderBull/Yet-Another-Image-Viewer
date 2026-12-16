# Reuse the pinned vcpkg port, including its patches and threading settings.
set(CURRENT_PORT_DIR "${SCRIPTS}/../ports/libraw")
list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS -DENABLE_X3FTOOLS=ON)
include("${CURRENT_PORT_DIR}/portfile.cmake")
file(WRITE "${CURRENT_PACKAGES_DIR}/share/libraw/x3f-enabled" "ENABLE_X3FTOOLS=ON\n")
file(READ "${SOURCE_PATH}/src/x3f/x3f_utils_patched.cpp" header LIMIT 4096)
string(FIND "${header}" "*/" end)
string(SUBSTRING "${header}" 0 ${end} notice)
file(APPEND "${CURRENT_PACKAGES_DIR}/share/libraw/copyright" "\n${notice}*/\n")
