cmake_minimum_required(VERSION 3.20)
project(archiver-debian-package LANGUAGES NONE)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Build the Debian package on Linux with dpkg-dev installed.")
endif()

set(ARCHIVER_BUILD_DIR "${CMAKE_CURRENT_LIST_DIR}/../../build" CACHE PATH
    "Directory containing the Release build of archiver-cpp")
get_filename_component(source_dir "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
load_cache("${ARCHIVER_BUILD_DIR}" READ_WITH_PREFIX upstream_ CMAKE_PROJECT_VERSION)
if(NOT upstream_CMAKE_PROJECT_VERSION)
    message(FATAL_ERROR "Configure and build archiver-cpp before packaging.")
endif()

install(PROGRAMS "${ARCHIVER_BUILD_DIR}/archiver" "${ARCHIVER_BUILD_DIR}/rarc"
        DESTINATION bin)
install(FILES "${source_dir}/LICENSE" DESTINATION share/doc/archiver-cpp RENAME copyright)
foreach(library IN ITEMS zlib bzip2 zstd)
    install(FILES "${source_dir}/third_party/${library}/LICENSE"
            DESTINATION share/doc/archiver-cpp RENAME "LICENSE-${library}")
endforeach()

set(CPACK_GENERATOR DEB)
set(CPACK_PACKAGE_NAME archiver-cpp)
set(CPACK_PACKAGE_VERSION "${upstream_CMAKE_PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Archive manager and command-line compression tools")
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "urfox101 <364060288+urfox101@users.noreply.github.com>")
set(CPACK_DEBIAN_PACKAGE_SECTION utils)
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_PACKAGING_INSTALL_PREFIX /usr)
set(CPACK_STRIP_FILES ON)
include(CPack)
