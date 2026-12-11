cmake_minimum_required(VERSION 3.20)
project(archiver-cpp VERSION 1.4.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(ARCHIVER_BUILD_TESTS "Build GoogleTest unit and integration tests" ON)
option(ARCHIVER_ENABLE_SANITIZERS "Enable ASan + UBSan on Linux/macOS" OFF)
option(ARCHIVER_BUILD_BENCHMARKS "Build the ZIP and GUI model benchmark" OFF)

# ---------------------------------------------------------------------------
# Third-party static compression libraries (zero external DLL dependencies)
# ---------------------------------------------------------------------------

# 1. zlib (static)
set(ZLIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zlib")
set(ZLIB_SOURCES
    "${ZLIB_DIR}/adler32.c"
    "${ZLIB_DIR}/compress.c"
    "${ZLIB_DIR}/crc32.c"
    "${ZLIB_DIR}/deflate.c"
    "${ZLIB_DIR}/gzclose.c"
    "${ZLIB_DIR}/gzlib.c"
    "${ZLIB_DIR}/gzread.c"
    "${ZLIB_DIR}/gzwrite.c"
    "${ZLIB_DIR}/infback.c"
    "${ZLIB_DIR}/inffast.c"
    "${ZLIB_DIR}/inflate.c"
    "${ZLIB_DIR}/inftrees.c"
    "${ZLIB_DIR}/trees.c"
    "${ZLIB_DIR}/uncompr.c"
    "${ZLIB_DIR}/zutil.c"
)
add_library(archiver_zlib STATIC ${ZLIB_SOURCES})
target_include_directories(archiver_zlib PUBLIC "${ZLIB_DIR}")
if(NOT MSVC)
    target_compile_options(archiver_zlib PRIVATE -w)
endif()

# 2. bzip2 (static)
set(BZIP2_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/bzip2")
set(BZIP2_SOURCES
    "${BZIP2_DIR}/blocksort.c"
    "${BZIP2_DIR}/huffman.c"
    "${BZIP2_DIR}/crctable.c"
    "${BZIP2_DIR}/randtable.c"
    "${BZIP2_DIR}/compress.c"
    "${BZIP2_DIR}/decompress.c"
    "${BZIP2_DIR}/bzlib.c"
)
add_library(archiver_bzip2 STATIC ${BZIP2_SOURCES})
target_include_directories(archiver_bzip2 PUBLIC "${BZIP2_DIR}")
if(NOT MSVC)
    target_compile_options(archiver_bzip2 PRIVATE -w)
endif()

# 3. zstd (static, multi-threaded)
set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_MULTITHREAD_SUPPORT ON CACHE BOOL "" FORCE)
add_subdirectory(third_party/zstd/build/cmake EXCLUDE_FROM_ALL)

# ---------------------------------------------------------------------------
# Project warning & sanitizer interface target
# ---------------------------------------------------------------------------
add_library(archiver_warnings INTERFACE)
if(MSVC)
    target_compile_options(archiver_warnings INTERFACE /W4 /utf-8)
else()
    target_compile_options(archiver_warnings INTERFACE -Wall -Wextra -Wpedantic)
endif()

if(ARCHIVER_ENABLE_SANITIZERS AND NOT WIN32 AND NOT MSVC)
    target_compile_options(archiver_warnings INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
    target_link_options(archiver_warnings INTERFACE -fsanitize=address,undefined)
endif()

# ---------------------------------------------------------------------------
# Core Library: archiver_core
# ---------------------------------------------------------------------------
find_package(Threads REQUIRED)

add_library(archiver_core STATIC
    src/core/crypto.cpp
    src/core/tar_codec.cpp
    src/core/codecs.cpp
    src/core/zip_codec.cpp
    src/core/archive_ops.cpp
    src/core/overwrite.cpp
    src/core/batch.cpp
    src/core/convert.cpp
    src/core/preview_util.cpp
    src/core/utils.cpp
    src/core/windows_shell.cpp
    src/core/hash.cpp
    src/core/cli_compat.cpp
)
target_compile_features(archiver_core PUBLIC cxx_std_20)
target_include_directories(archiver_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core
)
target_link_libraries(archiver_core
    PUBLIC
        Threads::Threads
    PRIVATE
        archiver_warnings
        archiver_zlib
        archiver_bzip2
        libzstd_static
)
if(WIN32)
    target_link_libraries(archiver_core PRIVATE bcrypt advapi32 shell32 shlwapi)
endif()

# ---------------------------------------------------------------------------
# CLI Binary: rarc
# ---------------------------------------------------------------------------
add_executable(rarc
    src/cli/rarc_main.cpp
)
target_compile_features(rarc PRIVATE cxx_std_20)
target_compile_definitions(rarc PRIVATE ARCHIVER_VERSION="${PROJECT_VERSION}")
target_link_libraries(rarc PRIVATE archiver_core archiver_warnings)

# ---------------------------------------------------------------------------
# Main Application Binary: archiver (Win32 GUI on Windows, CLI/TUI on POSIX)
# ---------------------------------------------------------------------------
set(ARCHIVER_APP_SOURCES
    src/gui/app_args.cpp
    src/gui/gui_model.cpp
    src/gui/icon_pack.cpp
    src/gui/main.cpp
)
if(WIN32)
    set(ARCHIVER_RESOURCE_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/resources.rc")
    configure_file(src/gui/resources.rc.in "${ARCHIVER_RESOURCE_SCRIPT}" @ONLY)
    # Resource compilers do not consistently report files referenced by ICON and RCDATA.
    file(GLOB ARCHIVER_ICON_ASSETS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/default/*.ico"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/default/*.png"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/default/*.svg"
    )
    set_property(SOURCE "${ARCHIVER_RESOURCE_SCRIPT}" PROPERTY OBJECT_DEPENDS
        "${ARCHIVER_ICON_ASSETS};${CMAKE_CURRENT_SOURCE_DIR}/assets/icons/default/pack.json;${CMAKE_CURRENT_SOURCE_DIR}/src/gui/app.manifest;${CMAKE_CURRENT_SOURCE_DIR}/src/gui/resource_ids.hpp"
    )
    list(APPEND ARCHIVER_APP_SOURCES
        src/gui/svg_renderer.cpp
        src/gui/win32_dialogs.cpp
        src/gui/win32_gui.cpp
        src/gui/explorer_actions.cpp
        "${ARCHIVER_RESOURCE_SCRIPT}"
    )
endif()

add_executable(archiver ${ARCHIVER_APP_SOURCES})
target_compile_features(archiver PRIVATE cxx_std_20)
target_compile_definitions(archiver PRIVATE ARCHIVER_VERSION="${PROJECT_VERSION}")
target_include_directories(archiver PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/gui)
target_link_libraries(archiver PRIVATE archiver_core archiver_warnings)
if(WIN32)
    set_target_properties(archiver PROPERTIES WIN32_EXECUTABLE TRUE)
    target_link_libraries(archiver PRIVATE
        comctl32 comdlg32 shell32 advapi32 gdi32 user32
        gdiplus ole32 shlwapi uxtheme windowscodecs
    )
endif()

if(ARCHIVER_BUILD_BENCHMARKS)
    add_executable(archiver_benchmark tests/benchmarks/archive_benchmark.cpp src/gui/gui_model.cpp)
    target_include_directories(archiver_benchmark PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/gui)
    target_link_libraries(archiver_benchmark PRIVATE archiver_core archiver_warnings)
endif()

# ---------------------------------------------------------------------------
# Tests (GoogleTest + CTest)
# ---------------------------------------------------------------------------
if(ARCHIVER_BUILD_TESTS)
    enable_testing()
    find_package(GTest REQUIRED)
    include(GoogleTest)

    add_executable(archiver_unit_tests
        tests/unit/test_core.cpp
        tests/unit/test_gui_model.cpp
        tests/unit/test_icon_pack.cpp
        tests/unit/test_utils.cpp
        tests/unit/test_compat.cpp
        tests/unit/test_properties.cpp
        tests/unit/test_invariants.cpp
        src/gui/app_args.cpp
        src/gui/gui_model.cpp
        src/gui/icon_pack.cpp
    )
    target_compile_features(archiver_unit_tests PRIVATE cxx_std_20)
    target_compile_definitions(archiver_unit_tests PRIVATE
        ARCHIVER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_include_directories(archiver_unit_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/gui)
    target_link_libraries(archiver_unit_tests
        PRIVATE
            archiver_core
            archiver_warnings
            GTest::gtest
            GTest::gtest_main
    )
    gtest_discover_tests(archiver_unit_tests)

    add_executable(archiver_cli_tests
        tests/integration/test_rarc_cli.cpp
    )
    target_compile_features(archiver_cli_tests PRIVATE cxx_std_20)
    target_compile_definitions(archiver_cli_tests PRIVATE
        ARCHIVER_VERSION="${PROJECT_VERSION}"
        ARCHIVER_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
        RARC_BIN_PATH="$<TARGET_FILE:rarc>"
        ARCHIVER_BIN_PATH="$<TARGET_FILE:archiver>"
    )
    target_link_libraries(archiver_cli_tests
        PRIVATE
            archiver_core
            archiver_warnings
            GTest::gtest
            GTest::gtest_main
    )
    add_dependencies(archiver_cli_tests rarc archiver)
    gtest_discover_tests(archiver_cli_tests)
endif()
