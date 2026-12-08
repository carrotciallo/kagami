# SPDX-License-Identifier: Apache-2.0
# Pinned third-party dependencies (AGENTS.md §3.4, §4.4). Every download is hash-checked.

include(FetchContent)

# --- Slang (Apache-2.0 WITH LLVM-exception), exact release pin --------------------------------
set(KAGAMI_SLANG_VERSION "2026.22.1")
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    set(_slang_asset "slang-${KAGAMI_SLANG_VERSION}-linux-x86_64-glibc-2.28.tar.gz")
    set(_slang_sha256 "0c0e243ac15b7878237e6854313f45c791408227d5bc634f3ad1ac487edbfaf5")
elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "Windows" AND CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64")
    set(_slang_asset "slang-${KAGAMI_SLANG_VERSION}-windows-x86_64.zip")
    set(_slang_sha256 "e72344f7b0323cec8b039c534caaf4680e7ba629489fc796ea4c7f7adb7deb68")
else()
    message(FATAL_ERROR "No pinned Slang release for ${CMAKE_HOST_SYSTEM_NAME}/${CMAKE_HOST_SYSTEM_PROCESSOR}.")
endif()

FetchContent_Declare(kagami_slang
    URL "https://github.com/shader-slang/slang/releases/download/v${KAGAMI_SLANG_VERSION}/${_slang_asset}"
    URL_HASH SHA256=${_slang_sha256}
    DOWNLOAD_EXTRACT_TIMESTAMP ON)
FetchContent_MakeAvailable(kagami_slang)

# Locate the config inside the pinned archive only. A cached or environment slang_DIR (e.g. a
# Vulkan SDK with the same version) must not win, so slang_DIR is forced to the archive.
find_file(_slang_config slangConfig.cmake
    PATHS "${kagami_slang_SOURCE_DIR}"
    PATH_SUFFIXES lib64/cmake/slang lib/cmake/slang cmake
    NO_DEFAULT_PATH NO_CACHE NO_CMAKE_FIND_ROOT_PATH REQUIRED)
cmake_path(GET _slang_config PARENT_PATH _slang_config_dir)
set(slang_DIR "${_slang_config_dir}" CACHE PATH "Pinned Slang config directory" FORCE)
# Slang is a host tool: a cross toolchain's sysroot must not re-root its lookup.
find_package(slang CONFIG REQUIRED NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH
             PATHS "${_slang_config_dir}")
if(NOT slang_VERSION VERSION_EQUAL KAGAMI_SLANG_VERSION)
    message(FATAL_ERROR "Slang ${slang_VERSION} found, ${KAGAMI_SLANG_VERSION} pinned.")
endif()
get_target_property(KAGAMI_SLANGC slang::slangc IMPORTED_LOCATION_RELEASE)
get_target_property(_slang_library slang::slang IMPORTED_LOCATION_RELEASE)
foreach(_artifact IN ITEMS KAGAMI_SLANGC _slang_library)
    if(NOT ${_artifact} OR NOT EXISTS "${${_artifact}}")
        message(FATAL_ERROR "Pinned Slang artifact ${_artifact} not found in ${kagami_slang_SOURCE_DIR}.")
    endif()
    cmake_path(IS_PREFIX kagami_slang_SOURCE_DIR "${${_artifact}}" NORMALIZE _inside)
    if(NOT _inside)
        message(FATAL_ERROR "${_artifact} (${${_artifact}}) is outside the pinned Slang archive.")
    endif()
endforeach()

# --- Tracy (BSD-3-Clause), opt-in profiling client ----------------------------------------------
# Release v0.15.0 (2026-11-05). Events are streamed to a connected profiler, or buffered until
# one connects; KAGAMI_ENABLE_TRACY is off by default and only the `profile` preset enables it.
if(KAGAMI_ENABLE_TRACY)
    set(TRACY_ENABLE ON CACHE BOOL "" FORCE)
    set(TRACY_STATIC ON CACHE BOOL "" FORCE)
    FetchContent_Declare(kagami_tracy
        URL "https://github.com/wolfpld/tracy/archive/refs/tags/v0.15.0.tar.gz"
        URL_HASH SHA256=3d57da54aa67d7875da1e8fecd0bd5957675cef73c27dd52bffb6ab8d290a5e6
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SYSTEM)
    FetchContent_MakeAvailable(kagami_tracy)
endif()

# --- doctest (MIT), test-only -------------------------------------------------------------------
if(KAGAMI_BUILD_TESTS)
    set(DOCTEST_WITH_TESTS OFF CACHE BOOL "" FORCE)
    set(DOCTEST_NO_INSTALL ON CACHE BOOL "" FORCE)
    FetchContent_Declare(kagami_doctest
        URL "https://github.com/doctest/doctest/archive/refs/tags/v2.5.3.tar.gz"
        URL_HASH SHA256=174ebc4e769928959614789c5b4e9c3d0a0f81a62bb608756b127bfebfb21331
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SYSTEM)
    FetchContent_MakeAvailable(kagami_doctest)
endif()

# Copies the pinned Slang runtime DLLs next to a Windows executable. Without them the loader
# raises a modal "DLL not found" error that blocks unattended test runs.
function(kagami_copy_slang_runtime target)
    if(NOT WIN32)
        return()
    endif()
    file(GLOB _dlls "${kagami_slang_SOURCE_DIR}/bin/*.dll")
    if(NOT _dlls)
        message(FATAL_ERROR "No Slang runtime DLLs found in ${kagami_slang_SOURCE_DIR}/bin.")
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_dlls} "$<TARGET_FILE_DIR:${target}>"
        VERBATIM)
endfunction()

# --- Vulkan (Charter §7): headers, loader shim and allocator ------------------------------------
# Only engine/rhi links these targets (privately); the layering check keeps their headers out of
# every other translation unit. Every Vulkan entry point is loaded at runtime through volk, so no
# build needs a Vulkan SDK or loader import library, and a host without a loader fails cleanly.

# Vulkan-Headers (Apache-2.0 OR MIT). >= 1.4.357 per AGENTS.md §4.4.
set(KAGAMI_VULKAN_SDK_TAG "vulkan-sdk-1.4.363.0")
FetchContent_Declare(kagami_vulkan_headers
    URL "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/${KAGAMI_VULKAN_SDK_TAG}.tar.gz"
    URL_HASH SHA256=4a078be12bef21cfebc09d878b77a63cff9d68f899254a0b00d0e37ef73e7f7e
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_headers_only)
# volk (MIT), same SDK tag as the headers it is generated from.
FetchContent_Declare(kagami_volk
    URL "https://github.com/zeux/volk/archive/refs/tags/${KAGAMI_VULKAN_SDK_TAG}.tar.gz"
    URL_HASH SHA256=1547d8d74395d4048fb3f4a6313da56db626e89b55db238d0d7e8944c8a645f3
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_headers_only)
# Vulkan Memory Allocator (MIT).
FetchContent_Declare(kagami_vma
    URL "https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/archive/refs/tags/v3.5.0.tar.gz"
    URL_HASH SHA256=c5f3db848fca9cb9726b41f256cc3007773321fa92a86d1e0902e66474e8a9e3
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_headers_only)
# SOURCE_SUBDIR points at a directory without CMakeLists.txt: the archives are only unpacked,
# and the targets below are defined here instead of by the upstream build scripts.
FetchContent_MakeAvailable(kagami_vulkan_headers kagami_volk kagami_vma)

enable_language(C)

add_library(kagami_vulkan_headers INTERFACE)
target_include_directories(kagami_vulkan_headers SYSTEM INTERFACE
    "${kagami_vulkan_headers_SOURCE_DIR}/include")
# volk supplies every entry point; prototypes from vulkan_core.h must never be linked against.
target_compile_definitions(kagami_vulkan_headers INTERFACE VK_NO_PROTOTYPES)

add_library(kagami_volk STATIC "${kagami_volk_SOURCE_DIR}/volk.c")
target_include_directories(kagami_volk SYSTEM PUBLIC "${kagami_volk_SOURCE_DIR}")
target_link_libraries(kagami_volk PUBLIC kagami_vulkan_headers ${CMAKE_DL_LIBS})

# VMA's implementation lives in a generated translation unit so the strict first-party warning
# set and clang-tidy never apply to it.
set(_kagami_vma_impl "${PROJECT_BINARY_DIR}/kagami_generated/vma_impl.cpp")
file(CONFIGURE OUTPUT "${_kagami_vma_impl}" CONTENT [[
// Generated by cmake/KagamiDependencies.cmake. Vulkan Memory Allocator implementation unit.
#include <volk.h>
#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>
]])
add_library(kagami_vma STATIC "${_kagami_vma_impl}")
target_include_directories(kagami_vma SYSTEM PUBLIC "${kagami_vma_SOURCE_DIR}/include")
target_compile_definitions(kagami_vma PUBLIC VMA_STATIC_VULKAN_FUNCTIONS=0 VMA_DYNAMIC_VULKAN_FUNCTIONS=0)
target_compile_features(kagami_vma PRIVATE cxx_std_23)
target_link_libraries(kagami_vma PUBLIC kagami_volk)

# --- Mirror-0 asset, geometry and MCP dependencies (docs/prototype.md §7) -----------------------
# Each archive is unpacked only (SOURCE_SUBDIR without CMakeLists.txt); the targets below compile
# the sources with the dependency's defaults, outside the first-party warning policy.

# cgltf v1.15 (MIT): runtime glTF parsing, a tracked Mirror-0 shortcut until the Phase 5a cooker.
FetchContent_Declare(kagami_cgltf
    URL "https://github.com/jkuhlmann/cgltf/archive/refs/tags/v1.15.tar.gz"
    URL_HASH SHA256=84e352092e5cd6aab7f66de62ddb66beb5e6f18d412ca9d12950d7a55bfef25a
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_headers_only)
# meshoptimizer v1.3 (MIT): meshlet generation.
FetchContent_Declare(kagami_meshoptimizer
    URL "https://github.com/zeux/meshoptimizer/archive/refs/tags/v1.3.tar.gz"
    URL_HASH SHA256=ca4f47d451201593904b9e3067fa54b65db94bc34ab5173864950862b748a145
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_headers_only)
# stb (MIT or public domain), commit of 2026-11-19: stb_image (texture decode) and
# stb_image_write (PNG captures).
FetchContent_Declare(kagami_stb
    URL "https://github.com/nothings/stb/archive/6b5799bae8a1fe3792691ef4b72ae26434c3e799.tar.gz"
    URL_HASH SHA256=87e9ecd2d2e0cb8fa35bf5a93ea6ca3999595ea4f0a4738ed1aac0a34cbd4da9
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_headers_only)
# yyjson 0.13.0 (MIT): MCP JSON.
FetchContent_Declare(kagami_yyjson
    URL "https://github.com/ibireme/yyjson/archive/refs/tags/0.13.0.tar.gz"
    URL_HASH SHA256=34e0f62a2bc11ab20d601e8ca1cc2b2079503aa45119a19133d89d19b94a0fae
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_headers_only)
FetchContent_MakeAvailable(kagami_cgltf kagami_meshoptimizer kagami_stb kagami_yyjson)

set(_kagami_generated "${PROJECT_BINARY_DIR}/kagami_generated")

file(CONFIGURE OUTPUT "${_kagami_generated}/cgltf_impl.c" CONTENT [[
/* Generated by cmake/KagamiDependencies.cmake. cgltf implementation unit. */
#define CGLTF_IMPLEMENTATION
#include <cgltf.h>
]])
add_library(kagami_cgltf STATIC "${_kagami_generated}/cgltf_impl.c")
target_include_directories(kagami_cgltf SYSTEM PUBLIC "${kagami_cgltf_SOURCE_DIR}")

file(GLOB _kagami_meshopt_sources "${kagami_meshoptimizer_SOURCE_DIR}/src/*.cpp")
add_library(kagami_meshoptimizer STATIC ${_kagami_meshopt_sources})
target_include_directories(kagami_meshoptimizer SYSTEM PUBLIC "${kagami_meshoptimizer_SOURCE_DIR}/src")
target_compile_features(kagami_meshoptimizer PRIVATE cxx_std_23)

# Only this unit defines the stb implementations (FLIP.h, used by tests, does not).
file(CONFIGURE OUTPUT "${_kagami_generated}/stb_impl.c" CONTENT [[
/* Generated by cmake/KagamiDependencies.cmake. stb_image / stb_image_write implementation unit. */
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image.h>
#include <stb_image_write.h>
]])
add_library(kagami_stb STATIC "${_kagami_generated}/stb_impl.c")
target_include_directories(kagami_stb SYSTEM PUBLIC "${kagami_stb_SOURCE_DIR}")
# Memory-only I/O: file access goes through the engine (Charter §5).
target_compile_definitions(kagami_stb PUBLIC STBI_NO_STDIO STBI_WRITE_NO_STDIO)

add_library(kagami_yyjson STATIC "${kagami_yyjson_SOURCE_DIR}/src/yyjson.c")
target_include_directories(kagami_yyjson SYSTEM PUBLIC "${kagami_yyjson_SOURCE_DIR}/src")

# xxHash v0.8.4 (BSD-2-Clause), xxhash.h only: content hashes and state hashes (Phase 5a). The
# repository's xxhsum CLI is GPL-2.0 and is never fetched. engine/core/src/hash.cpp inlines it.
FetchContent_Declare(kagami_xxhash
    URL "https://raw.githubusercontent.com/Cyan4973/xxHash/c87183a77d67f7d37e3d2d1b7eaac5e7c695e4f0/xxhash.h"
    URL_HASH SHA256=3dc8d161e867a62d3417f7885b55fdaded8b7b497e2f165d05c94f4fe24f2ca4
    DOWNLOAD_NO_EXTRACT ON)
FetchContent_MakeAvailable(kagami_xxhash)
add_library(kagami_xxhash INTERFACE)
target_include_directories(kagami_xxhash SYSTEM INTERFACE "${kagami_xxhash_SOURCE_DIR}")

# FLIP (BSD-3-Clause), commit of 2026-10-13: perceptual image comparison in tests only.
if(KAGAMI_BUILD_TESTS)
    FetchContent_Declare(kagami_flip
        URL "https://raw.githubusercontent.com/NVlabs/flip/d3ab02a4425eb167d8a4021b382a2bafc6e6c838/src/cpp/FLIP.h"
        URL_HASH SHA256=c6dfe508adb7802a9f602114ece3d822dccb739ba389b97320c91cf2b1ddbc07
        DOWNLOAD_NO_EXTRACT ON)
    FetchContent_MakeAvailable(kagami_flip)
    add_library(kagami_flip INTERFACE)
    target_include_directories(kagami_flip SYSTEM INTERFACE "${kagami_flip_SOURCE_DIR}")
endif()

# Mirror-0 sample content (docs/prototype.md §2): Khronos glTF-Sample-Assets at commit e124e8d
# (2026-11-20), all CC0-1.0. Each file is 8-11 MB, above the in-tree binary limit (AGENTS.md
# §3.1), so it is fetched by hash into the build tree instead of committed under assets/.
set(KAGAMI_SAMPLE_MODEL_DIR "${CMAKE_BINARY_DIR}/_deps/kagami_sample_models")
set(_kagami_sample_commit e124e8d8d7330a5372bc2b4d00d39a4a9d7997ea)
foreach(_entry IN ITEMS
        "BoomBox:f8b918445ebdd006768232205a62f5182d2208ca57f84c6ccc084943c0bc8f15"
        "Lantern:a79458c4b02d695187a952f23a63b8bf278e7bc3d316a3c2a314f2d6974181f1"
        "WaterBottle:b337e526fd6a162013c2984aeec163f5fbb4f717252724dfc3f3458bd51df94b"
        "Avocado:ccc9c3ce56423720b09399c2351537207cd5a65f859f9e6e2f30922762f3abd4")
    string(REPLACE ":" ";" _entry "${_entry}")
    list(GET _entry 0 _model)
    list(GET _entry 1 _sha256)
    file(DOWNLOAD
        "https://raw.githubusercontent.com/KhronosGroup/glTF-Sample-Assets/${_kagami_sample_commit}/Models/${_model}/glTF-Binary/${_model}.glb"
        "${KAGAMI_SAMPLE_MODEL_DIR}/${_model}.glb"
        EXPECTED_HASH SHA256=${_sha256})
endforeach()
