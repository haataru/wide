cmake_minimum_required(VERSION 3.25)
project(WideDB VERSION 1.0.0 LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Wide requires Linux io_uring")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(FetchContent)
include(CTest)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBURING REQUIRED IMPORTED_TARGET liburing)

# xxHash is compiled inline in BloomFilter; no consumer dependency.
FetchContent_Declare(
    xxHash
    GIT_REPOSITORY https://github.com/Cyan4973/xxHash.git
    GIT_TAG        v0.8.2
)
FetchContent_MakeAvailable(xxHash)

add_library(widedb_core STATIC
    src/io/io_buffer.cpp
    src/io/io_uring_context.cpp
    src/io/event_loop.cpp
    src/io/async_file.cpp
    src/storage/bloom_filter.cpp
    src/storage/sstable.cpp
    src/storage/sstable_cursor.cpp
)
add_library(Wide::core ALIAS widedb_core)
set_target_properties(widedb_core PROPERTIES EXPORT_NAME core)
target_include_directories(widedb_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/wide>
    PRIVATE
        ${xxhash_SOURCE_DIR}
)
target_compile_features(widedb_core PUBLIC cxx_std_23)
target_link_libraries(widedb_core PUBLIC PkgConfig::LIBURING)

target_compile_options(widedb_core PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Werror
    -fno-exceptions
)

if(BUILD_TESTING)
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    add_compile_definitions(GTEST_HAS_EXCEPTIONS=0)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG        v1.14.0
    )
    FetchContent_MakeAvailable(googletest)
    add_subdirectory(tests/unit)
endif()

option(WIDE_BUILD_BENCHMARKS "Build the SSTable benchmark harness" OFF)
if(WIDE_BUILD_BENCHMARKS)
    add_executable(wide_bench benchmarks/wide_bench.cpp)
    target_link_libraries(wide_bench PRIVATE Wide::core)
    target_compile_options(wide_bench PRIVATE -Wall -Wextra -Wpedantic -Werror)
    if(BUILD_TESTING)
        add_test(NAME WideBenchmarkSmoke COMMAND wide_bench 1000 32 200)
    endif()
endif()

install(TARGETS widedb_core EXPORT WideTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY src/common src/io src/storage
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/wide
    FILES_MATCHING PATTERN "*.h"
)

set(WIDE_CMAKE_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/Wide")
configure_package_config_file(cmake/WideConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/WideConfig.cmake"
    INSTALL_DESTINATION "${WIDE_CMAKE_INSTALL_DIR}"
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/WideConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion
)
install(EXPORT WideTargets NAMESPACE Wide:: DESTINATION "${WIDE_CMAKE_INSTALL_DIR}")
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/WideConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/WideConfigVersion.cmake"
    DESTINATION "${WIDE_CMAKE_INSTALL_DIR}"
)
install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/Wide")
install(FILES "${xxhash_SOURCE_DIR}/LICENSE"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/Wide"
    RENAME xxHash-LICENSE
)
