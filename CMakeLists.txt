# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.30)

project(kagami
    VERSION 0.0.0
    DESCRIPTION "Experimental ray-traced 3D and HD-2D engine"
    LANGUAGES CXX)

if(PROJECT_SOURCE_DIR STREQUAL PROJECT_BINARY_DIR)
    message(FATAL_ERROR "In-source builds are not allowed; use a CMake preset (build/<preset>).")
endif()

option(KAGAMI_BUILD_TESTS "Build Kagami tests" ON)
option(KAGAMI_ENABLE_CLANG_TIDY "Run clang-tidy on Kagami targets while compiling" OFF)
set(KAGAMI_CLANG_TIDY_CACHE "" CACHE PATH
    "Directory that remembers which sources passed clang-tidy; empty checks every time")
option(KAGAMI_ENABLE_TRACY "Build the Tracy profiler client into the engine (profile preset)" OFF)
# Developer panels never ship (Charter §14.4), so release builds leave them out.
set(_kagami_overlay_default ON)
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    set(_kagami_overlay_default OFF)
endif()
option(KAGAMI_DEBUG_OVERLAY "Build the debug panel of the viewer" ${_kagami_overlay_default})
option(KAGAMI_SHIPPING "Build programs for players (docs/shipping.md §6)" OFF)
if(KAGAMI_SHIPPING AND (KAGAMI_ENABLE_TRACY OR KAGAMI_DEBUG_OVERLAY OR KAGAMI_BUILD_TESTS))
    message(FATAL_ERROR "KAGAMI_SHIPPING excludes Tracy, the debug overlay and the tests.")
endif()
set(KAGAMI_SANITIZER "" CACHE STRING
    "Sanitizers for all targets: empty, 'address;undefined' or 'thread'")

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(KagamiCompilerOptions)
include(KagamiDependencies)
include(KagamiSlang)
include(KagamiModules)
include(KagamiNotices)
include(KagamiGame)

# kagami_cook output for assets/mirror0 (tools/CMakeLists.txt: kagami_mirror0_assets).
set(KAGAMI_MIRROR0_ASSET_DIR "${PROJECT_BINARY_DIR}/assets/mirror0")

add_subdirectory(engine)
add_subdirectory(shaders)
add_subdirectory(tools)
add_subdirectory(apps)
kagami_write_module_map("${PROJECT_BINARY_DIR}/kagami_module_map.cmake")

if(KAGAMI_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
