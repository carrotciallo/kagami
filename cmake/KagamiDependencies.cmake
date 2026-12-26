# SPDX-License-Identifier: Apache-2.0
# Pinned third-party dependencies (AGENTS.md §3.4, §4.4). Every download is hash-checked.

include(FetchContent)

# FETCHCONTENT_SOURCE_DIR_<NAME> and FETCHCONTENT_FULLY_DISCONNECTED skip PATCH_COMMAND, and an
# unpatched dependency builds but fails at run time.
function(_kagami_require_patch name script)
    set(_script "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/${script}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -DKAGAMI_PATCH_CHECK=ON -P "${_script}"
        WORKING_DIRECTORY "${${name}_SOURCE_DIR}"
        RESULT_VARIABLE _result ERROR_VARIABLE _error)
    if(NOT _result EQUAL 0)
        message(FATAL_ERROR "The sources of ${name} lack its patch. "
            "Run cmake -P \"${_script}\" in \"${${name}_SOURCE_DIR}\".\n${_error}")
    endif()
endfunction()

# --- Wayland protocols (MIT), 1.47 released 2025-12-15 -----------------------------------------
# Official release artifact: stable bytes, verified against the upstream release.
FetchContent_Declare(kagami_wayland_protocols_source
    URL "https://gitlab.freedesktop.org/wayland/wayland-protocols/-/releases/1.47/downloads/wayland-protocols-1.47.tar.xz"
    URL_HASH SHA256=5fd4349bcbc9bab9a46f8cf77d1f434296a7a052c87440a094f63fcf62a58e20
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_protocol_data_only)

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

# cgltf v1.15 (MIT): glTF parsing in the asset cooker.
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
# yyjson 0.13.0 (MIT): JSON for scenes, MCP, the cooker and schemac (kagami/core/json.hpp).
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

# Cluster LOD builder from the same meshoptimizer release (demo/clusterlod.h, MIT); used by the
# offline cooker only.
file(CONFIGURE OUTPUT "${_kagami_generated}/clusterlod_impl.cpp" CONTENT [[
// Generated by cmake/KagamiDependencies.cmake. clusterlod.h implementation unit.
#include <assert.h>
#include <float.h>
#include <math.h>
#include <string.h>
#include <meshoptimizer.h>
#define CLUSTERLOD_IMPLEMENTATION
#include <clusterlod.h>
]])
add_library(kagami_clusterlod STATIC "${_kagami_generated}/clusterlod_impl.cpp")
target_include_directories(kagami_clusterlod SYSTEM PUBLIC "${kagami_meshoptimizer_SOURCE_DIR}/demo")
target_link_libraries(kagami_clusterlod PUBLIC kagami_meshoptimizer)
target_compile_features(kagami_clusterlod PRIVATE cxx_std_23)

# Only this unit defines the stb implementations.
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

# Compressonator CMP_Core V4.6.0 (MIT, license/corelicense.txt): BC7/BC6H block encoders for the
# offline cooker only. The repository is large (GUI, bundled SDKs), so only the 34 files of the
# CMP_Core include closure are fetched, one by one, each pinned by SHA-256.
set(_kagami_cmp_dir "${CMAKE_BINARY_DIR}/_deps/kagami_cmp_core")
set(_kagami_cmp_commit 095a143ad8cfbf9ed5afa4ea63c735bfd0fd04dd)
foreach(_entry IN ITEMS
        "applications/_libs/cmp_math/cmp_math_common.cpp:ed9dd1d35ba411af97e958104affedfe2e361cf1fff0313df53c2fad2a66df01"
        "applications/_libs/cmp_math/cmp_math_common.h:20d3f7988c55a8e80e8615d2907e776d90f6dc36dc0e844a14ef5314413ac529"
        "applications/_libs/cmp_math/cpu_extensions.cpp:4198d33320372291f58eb7f95c343cb6a5eca98a2111c61e14c2dd198b982785"
        "applications/_libs/cmp_math/cpu_extensions.h:333959dd757045db2f2e91a2205eeaf746ef508ebbae278faee9f293ed36272f"
        "cmp_core/shaders/bc1_cmp.h:598b367f25aa28a0371d8e67125e7f28c01c88df131f81dd083be93c40a9df9a"
        "cmp_core/shaders/bc1_common_kernel.h:cf9baaad1a221c2458eeb0cee93cc5f04f22d8a30772dffb5693344e6489f028"
        "cmp_core/shaders/bc1_encode_kernel.cpp:7a1ae8b8531f281f124bb435dcd99131703def5ca03039a29e36bb97d0fc2a2f"
        "cmp_core/shaders/bc1_encode_kernel.h:157498c80baa98287923c311e7caf9102a207191a746ace91352078b7b8b3d3f"
        "cmp_core/shaders/bc2_encode_kernel.cpp:29faa87a6a4bc871a8cd6a653a615e2e5428f86c245373f5f9ac206c38cd9dbe"
        "cmp_core/shaders/bc2_encode_kernel.h:1abb48adf39a3da2bf281f04783b8932c55667b82c76d47cc8c296846a8f9d44"
        "cmp_core/shaders/bc3_encode_kernel.cpp:2943a851608e3520c27dbb02107415c153f00873485313e34c21175bc0d3a234"
        "cmp_core/shaders/bc3_encode_kernel.h:5c46ba260ad3b8641d5b6ccb6551b4100827cd1cb51b54430fc33b6665d238ce"
        "cmp_core/shaders/bc4_encode_kernel.cpp:e31c38e27310dc35f6c6f516edebf67605fba117a705208ffb2c82aeedf846f0"
        "cmp_core/shaders/bc4_encode_kernel.h:709b404e3a1aa6658107eeb1edbb1f290c180a43f64d739bdb2eda6f6326ae72"
        "cmp_core/shaders/bc5_encode_kernel.cpp:132460d539bcf2c75b0c4b80ce239d03789bb8e420400073cf2c443ec644f46f"
        "cmp_core/shaders/bc5_encode_kernel.h:a7a1258563339699c1ebee84c4c1c82c0347fa79b90584de2074eb9c95441f0e"
        "cmp_core/shaders/bc6_common_encoder.h:26b3159139af05efb1847e9217a52dedbf7bd0f3b16f743e21565e6be97dce46"
        "cmp_core/shaders/bc6_encode_kernel.cpp:a509fe57b014e52034c52d4992d2d128de53cd53b9b8268058d293e9b0a754d6"
        "cmp_core/shaders/bc6_encode_kernel.h:5bbe62539f70bba30e56c575dd0787caf113d84e8c6465997acf578c41d5f103"
        "cmp_core/shaders/bc7_common_encoder.h:36d1ff6373f85c4275d56b495843922c3498cd79c807e8771bcfa2be0fa93681"
        "cmp_core/shaders/bc7_encode_kernel.cpp:13951b1a6fbe8cbf1aade70431931e2fec3f4e9da9ad63868c453fd5ec763879"
        "cmp_core/shaders/bc7_encode_kernel.h:a405c12e8112dd71d42294c6ae8cf8f2740b9fa712e717cbcec214b90532043c"
        "cmp_core/shaders/bcn_common_api.h:263f122e8e8852ef70cad4b7b8c1e4308a622385dadc5c26aa854d5780cbf8bc"
        "cmp_core/shaders/bcn_common_kernel.h:df7309cb51d5d24dae4338f64f63b48e11a545fe025712e1b2db7b9daf09a224"
        "cmp_core/shaders/common_def.h:0dabb4880d9c2bf42a4fd617774fade505a9ef286f74354d53f5fa913b241428"
        "cmp_core/source/cmp_core.cpp:b772293a820ec07ad792bb617094f621774f675401893b7d91107f8659d7e199"
        "cmp_core/source/cmp_core.h:0610fd531315b14df5af0cab6732f27776d2a2e6a183306a5083d9064ec1a88c"
        "cmp_core/source/cmp_math_func.h:4a47c7575d3ee38a6192189c4f4da3f236ff716725c9c882bf07307a754e6dd0"
        "cmp_core/source/cmp_math_vec4.h:62481f35f597e426ce6db0873474a8fb8b5078426d0bba4d0e3b446ea42e35b4"
        "cmp_core/source/core_simd_avx512.cpp:869fcee6097aa7326d65612bc372b33a09052af4549b9fa6d9d7a16a7a60c68b"
        "cmp_core/source/core_simd_avx.cpp:9d44f0d6f22bb84471c99d46e59ace79a5f2549352a39d3e5567b99a09ee4f6b"
        "cmp_core/source/core_simd.h:83fa82fb21828367ff62a7544b6f67a40846d434c9a8a7f3f12226c94b27fa24"
        "cmp_core/source/core_simd_sse.cpp:7c04e918c752d8962d455706a981dc314fe08febd95390c3859191fe501e97d5"
        "license/corelicense.txt:a408ebd610b0e0390aaa4be2139808e84f1968a54cd8ef40de8a3bed43b38906")
    string(REPLACE ":" ";" _entry "${_entry}")
    list(GET _entry 0 _path)
    list(GET _entry 1 _sha256)
    # Skips a file whose hash already matches and re-fetches one left empty by a failed download.
    file(DOWNLOAD
        "https://raw.githubusercontent.com/GPUOpen-Tools/compressonator/${_kagami_cmp_commit}/${_path}"
        "${_kagami_cmp_dir}/${_path}"
        EXPECTED_HASH SHA256=${_sha256})
endforeach()
set(_kagami_cmp_sources
    cmp_core/source/cmp_core.cpp
    cmp_core/shaders/bc1_encode_kernel.cpp
    cmp_core/shaders/bc2_encode_kernel.cpp
    cmp_core/shaders/bc3_encode_kernel.cpp
    cmp_core/shaders/bc4_encode_kernel.cpp
    cmp_core/shaders/bc5_encode_kernel.cpp
    cmp_core/shaders/bc6_encode_kernel.cpp
    applications/_libs/cmp_math/cpu_extensions.cpp
    applications/_libs/cmp_math/cmp_math_common.cpp)
list(TRANSFORM _kagami_cmp_sources PREPEND "${_kagami_cmp_dir}/")
# Upstream pack_index() shifts a 32-bit word by up to 60 bits (undefined behavior that UBSan
# reports; x86 happens to mask the count). The pinned file stays untouched; a copy with the shift
# reduced to the intended (k % 8) * 4 is compiled instead.
file(READ "${_kagami_cmp_dir}/cmp_core/shaders/bc7_encode_kernel.cpp" _kagami_bc7)
set(_kagami_bc7_ub "packed_index[k / 8] |= (CGV_UINT32)(src_index[k] & 0x0F) << shift;")
string(FIND "${_kagami_bc7}" "${_kagami_bc7_ub}" _kagami_bc7_at)
if(_kagami_bc7_at EQUAL -1)
    message(FATAL_ERROR "CMP_Core bc7_encode_kernel.cpp no longer matches the pack_index patch")
endif()
string(REPLACE "${_kagami_bc7_ub}"
    "packed_index[k / 8] |= (CGV_UINT32)(src_index[k] & 0x0F) << (shift % 32);"
    _kagami_bc7 "${_kagami_bc7}")
# BC6H exports get_partition_subset(int,int,int) with different semantics and return type.
# Return types are not mangled: an out-of-line BC7 inline call can bind to BC6H's strong
# definition under sanitizers. Keep the BC7 lookup private, without changing the hot path.
set(_kagami_bc7_partition
    "INLINE CGV_UINT8 get_partition_subset(CGV_INT part_id, CGU_INT maxSubsets, CGV_INT index)")
string(FIND "${_kagami_bc7}" "${_kagami_bc7_partition}" _kagami_bc7_partition_at)
if(_kagami_bc7_partition_at EQUAL -1)
    message(FATAL_ERROR "CMP_Core bc7_encode_kernel.cpp no longer matches the partition linkage patch")
endif()
string(REPLACE "${_kagami_bc7_partition}" "static ${_kagami_bc7_partition}"
    _kagami_bc7 "${_kagami_bc7}")
file(CONFIGURE OUTPUT "${_kagami_generated}/cmp_core/bc7_encode_kernel.cpp"
    CONTENT "${_kagami_bc7}" @ONLY)
list(APPEND _kagami_cmp_sources "${_kagami_generated}/cmp_core/bc7_encode_kernel.cpp")
# BC1's SIMD endpoint search is referenced by cmp_core.cpp; each variant needs its own ISA flags.
# The cooker never enables SIMD, so BC6H/BC7 output is the portable scalar path on every host.
set(_kagami_cmp_simd sse avx avx512)
add_library(kagami_cmp_core STATIC ${_kagami_cmp_sources})
foreach(_isa IN LISTS _kagami_cmp_simd)
    set(_source "${_kagami_cmp_dir}/cmp_core/source/core_simd_${_isa}.cpp")
    target_sources(kagami_cmp_core PRIVATE "${_source}")
endforeach()
if(MSVC)
    target_compile_options(kagami_cmp_core PRIVATE /w)
    set_source_files_properties("${_kagami_cmp_dir}/cmp_core/source/core_simd_avx.cpp"
        PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
    set_source_files_properties("${_kagami_cmp_dir}/cmp_core/source/core_simd_avx512.cpp"
        PROPERTIES COMPILE_OPTIONS "/arch:AVX512")
else()
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|i.86)$")
        set_source_files_properties("${_kagami_cmp_dir}/cmp_core/source/core_simd_sse.cpp"
            PROPERTIES COMPILE_OPTIONS "-msse4.2")
        set_source_files_properties("${_kagami_cmp_dir}/cmp_core/source/core_simd_avx.cpp"
            PROPERTIES COMPILE_OPTIONS "-mavx2;-mfma")
        set_source_files_properties("${_kagami_cmp_dir}/cmp_core/source/core_simd_avx512.cpp"
            PROPERTIES COMPILE_OPTIONS "-mavx512f;-mavx512dq;-mavx512bw;-mavx512vl")
    endif()
    # Optimized even in Debug presets: unoptimized block encoding makes a cold cook ~10x slower.
    target_compile_options(kagami_cmp_core PRIVATE -w -O2)
endif()
if("undefined" IN_LIST KAGAMI_SANITIZER AND NOT MSVC)
    # Upstream BC6H shape search casts NaN to int on degenerate partitions, and endpts_fit() also
    # decompresses the second subset of one-region modes, which is uninitialized and never compared:
    # its sum may overflow. Suppress only these UBSan checks in that encoder TU; ASan, TSan and
    # remaining UBSan checks stay enabled.
    set_source_files_properties("${_kagami_cmp_dir}/cmp_core/shaders/bc6_encode_kernel.cpp"
        PROPERTIES COMPILE_OPTIONS "-fno-sanitize=float-cast-overflow,signed-integer-overflow")
endif()
if(MINGW)
    # CMP_Core shader sources call SSE4.1 floor intrinsics through bcn_common_api.h.
    set_source_files_properties(${_kagami_cmp_sources} PROPERTIES COMPILE_OPTIONS "-msse4.1")
    # MinGW enables _WIN32, so common_def.h omits these includes despite using unqualified C APIs.
    target_compile_options(kagami_cmp_core PRIVATE "SHELL:-include cstring" "SHELL:-include math.h")
endif()
target_include_directories(kagami_cmp_core SYSTEM PUBLIC "${_kagami_cmp_dir}/cmp_core/source"
    PRIVATE "${_kagami_cmp_dir}/cmp_core/shaders" "${_kagami_cmp_dir}/applications/_libs/cmp_math")
set_target_properties(kagami_cmp_core PROPERTIES CXX_CLANG_TIDY "")

# Sample content: Khronos glTF-Sample-Assets at commit e124e8d (2026-11-20), CC0-1.0 or CC-BY-4.0
# (owner-approved 2026-12-13 for the optical gallery, rendering.md §15; attribution in
# assets/LICENSES.md). The Mirror-0 room (docs/prototype.md §2) uses the first four. The files
# are up to 11 MB, so they are fetched by hash into the build tree instead of committed under assets/.
set(KAGAMI_SAMPLE_MODEL_DIR "${CMAKE_BINARY_DIR}/_deps/kagami_sample_models")
set(_kagami_sample_commit e124e8d8d7330a5372bc2b4d00d39a4a9d7997ea)
foreach(_entry IN ITEMS
        "BoomBox:f8b918445ebdd006768232205a62f5182d2208ca57f84c6ccc084943c0bc8f15"
        "Lantern:a79458c4b02d695187a952f23a63b8bf278e7bc3d316a3c2a314f2d6974181f1"
        "WaterBottle:b337e526fd6a162013c2984aeec163f5fbb4f717252724dfc3f3458bd51df94b"
        "Avocado:ccc9c3ce56423720b09399c2351537207cd5a65f859f9e6e2f30922762f3abd4"
        "GlassVaseFlowers:faa2e19329961652b585cc62132ef50b1d95dca8a6a2fd63409158e680563761"
        "DiffuseTransmissionPlant:1748be8847e24bdd5cb6c5ac2bfd0afe8f11efc4f85091148550555e47c7ee83"
        "DiffuseTransmissionTeacup:d4f567186fea262819aac6664cb9d7cef7f4600406038046771a69e10363935b"
        "AnisotropyBarnLamp:0e728826c30bd6f3a18a0911db9f5f9ddc2dafa8e20bf9c3312c9625d1e32a24"
        "IridescenceLamp:17cfdc79ec9e38fadb28db159734c5f9592ca423977b546e5057e350ba29ff13"
        "Fox:d97044e701822bac5a62696459b27d7b375aada5de8574ed4362edbba94771f7")
    string(REPLACE ":" ";" _entry "${_entry}")
    list(GET _entry 0 _model)
    list(GET _entry 1 _sha256)
    file(DOWNLOAD
        "https://raw.githubusercontent.com/KhronosGroup/glTF-Sample-Assets/${_kagami_sample_commit}/Models/${_model}/glTF-Binary/${_model}.glb"
        "${KAGAMI_SAMPLE_MODEL_DIR}/${_model}.glb"
        EXPECTED_HASH SHA256=${_sha256})
endforeach()

# --- Jolt Physics v5.7.0 (MIT), Tier 1 3D physics (Charter §15, Phase 5b) ------------------------
# Built through its own Build/CMakeLists.txt, whose compile options stay scoped to that directory.
# Double precision and cross-platform determinism are mandated by Charter §4/§6.3. Jolt's GPU
# compute backends are off (they would pull Vulkan/DX12/Metal into a CPU module), as are the
# object stream, debug renderer, profiler and install rules. RTTI stays on because engine/physics
# derives from Jolt interfaces and UBSan's vptr check needs type info. Jolt jobs run on the core
# job system (engine/physics/src/job_adapter.cpp); its thread pool is never instantiated.
foreach(_option IN ITEMS DOUBLE_PRECISION CROSS_PLATFORM_DETERMINISTIC CPP_RTTI_ENABLED)
    set(${_option} ON CACHE BOOL "" FORCE)
endforeach()
foreach(_option IN ITEMS OVERRIDE_CXX_FLAGS INTERPROCEDURAL_OPTIMIZATION
                         FLOATING_POINT_EXCEPTIONS_ENABLED ENABLE_ALL_WARNINGS ENABLE_OBJECT_STREAM
                         DEBUG_RENDERER_IN_DEBUG_AND_RELEASE PROFILER_IN_DEBUG_AND_RELEASE
                         ENABLE_INSTALL GENERATE_DEBUG_SYMBOLS
                         JPH_USE_DX12 JPH_USE_VK JPH_USE_MTL JPH_USE_CPU_COMPUTE)
    set(${_option} OFF CACHE BOOL "" FORCE)
endforeach()
# The C++ runtime is linked as KagamiCompilerOptions.cmake says: these three set their own.
foreach(_option IN ITEMS USE_STATIC_MSVC_RUNTIME_LIBRARY OPUS_STATIC_RUNTIME LUAU_STATIC_CRT)
    set(${_option} ${KAGAMI_SHIPPING} CACHE BOOL "" FORCE)
endforeach()
# Collision groups, mask and broad-phase tree in one object layer (docs/physics.md §2.2).
set(OBJECT_LAYER_BITS 32 CACHE STRING "" FORCE)
FetchContent_Declare(kagami_jolt
    URL "https://github.com/jrouwe/JoltPhysics/archive/refs/tags/v5.7.0.tar.gz"
    URL_HASH SHA256=9a0a405f2375dc4bd9f72486c56e1cbc7794c6a62e42fc48fadea45dfc93dacc
    PATCH_COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_LIST_DIR}/KagamiPatchJolt.cmake"
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR Build
    SYSTEM)
# Optimized even in Debug presets: an unoptimized solver makes the 36000-tick replay gate ~10x
# slower (sanitizer CI jobs). The flags are only changed for Jolt's directory scope.
# _DEBUG and the debug runtime stay, so the ABI matches the engine.
set(_kagami_debug_flags "${CMAKE_CXX_FLAGS_DEBUG}")
if(MSVC)
    string(APPEND CMAKE_CXX_FLAGS_DEBUG " /O2")
else()
    string(APPEND CMAKE_CXX_FLAGS_DEBUG " -O2")
endif()
FetchContent_MakeAvailable(kagami_jolt)
_kagami_require_patch(kagami_jolt KagamiPatchJolt.cmake)
set(CMAKE_CXX_FLAGS_DEBUG "${_kagami_debug_flags}")
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64"
   AND NOT CMAKE_VS_PLATFORM_NAME)
    # Jolt selects /arch and its JPH_USE_* definitions from CMAKE_VS_PLATFORM_NAME, which only
    # Visual Studio generators set: under Ninja MSVC would build Jolt for SSE2. Same instruction
    # sets as the other x64 compilers. No JPH_USE_FMADD: CROSS_PLATFORM_DETERMINISTIC forbids
    # it, and MSVC's /fp:precise does not contract into FMA.
    target_compile_options(Jolt PUBLIC /arch:AVX2)
    target_compile_definitions(Jolt PUBLIC JPH_USE_AVX2 JPH_USE_AVX JPH_USE_SSE4_1
                                           JPH_USE_SSE4_2 JPH_USE_LZCNT JPH_USE_TZCNT JPH_USE_F16C)
endif()
if(KAGAMI_SANITIZER)
    # Jolt only disables its allocators for its own ReleaseASAN/ReleaseTSAN configurations.
    # Sanitizer presets need them off too, or ASan cannot see inside Jolt's slab allocations:
    # Jolt then allocates through malloc, and engine/physics swaps the temp allocator for
    # TempAllocatorMalloc.
    target_compile_definitions(Jolt PUBLIC JPH_DISABLE_TEMP_ALLOCATOR JPH_DISABLE_CUSTOM_ALLOCATOR)
endif()
if(MINGW)
    # Jolt builds with AVX2 (public -mavx2), and MinGW GCC spills 32-byte vectors with aligned
    # moves although Win64 only guarantees 16-byte stack alignment (GCC bug 54412): emit
    # unaligned moves instead.
    target_compile_options(Jolt PUBLIC -Wa,-muse-unaligned-vector-move)
endif()

# --- ozz-animation 0.17.0 (MIT), pose evaluation (docs/animation.md §2) --------------------------
# Released 2026-08-01, approved 2026-12-23. Only the library sources are compiled: the runtime for
# engine/animation, the offline builders for the asset cooker. No samples, importers or tools.
FetchContent_Declare(kagami_ozz
    URL "https://github.com/guillaumeblanc/ozz-animation/archive/refs/tags/0.17.0.tar.gz"
    URL_HASH SHA256=22b4401c77a2be68acb0a8aa2e857f94dbaccfed3ab25e304a1ddea4c546e86b
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_sources_only)
FetchContent_MakeAvailable(kagami_ozz)
file(GLOB _kagami_ozz_sources
    "${kagami_ozz_SOURCE_DIR}/src/base/*/*.cc"
    "${kagami_ozz_SOURCE_DIR}/src/base/*.cc"
    "${kagami_ozz_SOURCE_DIR}/src/animation/runtime/*.cc")
file(GLOB _kagami_ozz_offline_sources "${kagami_ozz_SOURCE_DIR}/src/animation/offline/*.cc")
add_library(kagami_ozz STATIC ${_kagami_ozz_sources})
add_library(kagami_ozz_offline STATIC ${_kagami_ozz_offline_sources})
target_link_libraries(kagami_ozz_offline PUBLIC kagami_ozz)
target_include_directories(kagami_ozz SYSTEM PUBLIC "${kagami_ozz_SOURCE_DIR}/include")
# The reference maths: the SSE path uses rcpps and rsqrtps, whose results differ between CPU
# vendors, and a pose must not depend on the machine that replays it.
target_compile_definitions(kagami_ozz PUBLIC OZZ_BUILD_SIMD_REF)
foreach(_target IN ITEMS kagami_ozz kagami_ozz_offline)
    target_include_directories(${_target} PRIVATE "${kagami_ozz_SOURCE_DIR}/src")
    target_compile_features(${_target} PRIVATE cxx_std_17)
    target_compile_options(${_target} PRIVATE
        $<IF:$<CXX_COMPILER_ID:MSVC>,/fp:precise,-ffp-contract=off>)
endforeach()
if("undefined" IN_LIST KAGAMI_SANITIZER AND NOT MSVC)
    # The first growth of a MemoryStream copies 0 bytes from a null pointer.
    set_source_files_properties("${kagami_ozz_SOURCE_DIR}/src/base/io/stream.cc"
        PROPERTIES COMPILE_OPTIONS "-fno-sanitize=nonnull-attribute")
endif()

# --- Recast Navigation 1.6.0 (Zlib), navmesh tiles and paths (docs/gameplay.md §9.1) -------------
# Approved 2026-12-24. Recast builds tiles and Detour searches them; no crowds, tile cache or demo.
FetchContent_Declare(kagami_recast
    URL "https://github.com/recastnavigation/recastnavigation/archive/refs/tags/v1.6.0.tar.gz"
    URL_HASH SHA256=d48ca0121962fa0639502c0f56c4e3ae72f98e55d88727225444f500775c0074
    DOWNLOAD_NAME "recastnavigation-1.6.0.tar.gz"
    PATCH_COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_LIST_DIR}/KagamiPatchRecast.cmake"
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_sources_only)
FetchContent_MakeAvailable(kagami_recast)
_kagami_require_patch(kagami_recast KagamiPatchRecast.cmake)
file(GLOB _kagami_recast_sources "${kagami_recast_SOURCE_DIR}/Recast/Source/*.cpp"
    "${kagami_recast_SOURCE_DIR}/Detour/Source/*.cpp")
add_library(kagami_recast STATIC ${_kagami_recast_sources})
target_include_directories(kagami_recast SYSTEM PUBLIC "${kagami_recast_SOURCE_DIR}/Recast/Include"
                                                       "${kagami_recast_SOURCE_DIR}/Detour/Include")
# 32 bits do not hold the tiles of a large mesh and their polygons.
target_compile_definitions(kagami_recast PUBLIC DT_POLYREF64)
target_compile_features(kagami_recast PRIVATE cxx_std_17)
# A path must not depend on the machine that replays it. Optimized in debug builds too: a tick
# builds the tiles that an edit changed.
target_compile_options(kagami_recast PRIVATE
    $<IF:$<CXX_COMPILER_ID:MSVC>,/fp:precise,-ffp-contract=off>
    $<IF:$<CXX_COMPILER_ID:MSVC>,/O2,-O2>)

# --- Steam Audio 4.8.1 (Apache-2.0) and PFFFT (BSD-like), audio DSP (docs/audio.md §2) ------------
# Approved 2026-12-23. Only the DSP sources that engine/audio uses are compiled: no scene, simulation
# or serialization code, so no FlatBuffers, libmysofa, IPP, FFTW or ray tracer of any vendor.
FetchContent_Declare(kagami_pffft
    URL "https://github.com/marton78/pffft/archive/e0bf595c98ded55cc457a371c1b29c8cab552628.tar.gz"
    URL_HASH SHA256=d80286fbbe128fcad14140d7c77e27d063c2388a898c130f7c2d63c25b55cdcd
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_sources_only)
FetchContent_Declare(kagami_steam_audio
    URL "https://github.com/ValveSoftware/steam-audio/archive/refs/tags/v4.8.1.tar.gz"
    URL_HASH SHA256=a685cc0eedc45a58aa2a994b6597387babdc67cb1e31d9a5d3ba298238ab08d5
    DOWNLOAD_NAME "steam-audio-4.8.1.tar.gz"
    PATCH_COMMAND "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_LIST_DIR}/KagamiPatchSteamAudio.cmake"
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_sources_only)
FetchContent_MakeAvailable(kagami_pffft kagami_steam_audio)
_kagami_require_patch(kagami_steam_audio KagamiPatchSteamAudio.cmake)
set(_kagami_phonon_dir "${kagami_steam_audio_SOURCE_DIR}/core/src/core")
set(_kagami_phonon_sources log.cpp memory_allocator.cpp context.cpp math_functions.cpp
    array_math.cpp pffft_fft.cpp sh/spherical_harmonics.cc sh.cpp audio_buffer.cpp hrtf_map.cpp
    hrtf_map_factory.cpp hrtf_database.cpp speaker_layout.cpp panning_effect.cpp
    ambisonics_panning_effect.cpp overlap_add_convolution_effect.cpp
    overlap_save_convolution_effect.cpp impulse_response.cpp binaural_effect.cpp eq_effect.cpp
    iir.cpp bands.cpp window_function.cpp)
list(TRANSFORM _kagami_phonon_sources PREPEND "${_kagami_phonon_dir}/")
# Its built-in HRTF (CIPIC, a licence of its own) is replaced by a symbol nobody reads.
file(CONFIGURE OUTPUT "${_kagami_generated}/steam_audio/no_default_hrtf.cpp" CONTENT [[
// Generated by cmake/KagamiDependencies.cmake.
#include <cstdint>
extern std::uint8_t gDefaultHrtfData[];
std::uint8_t gDefaultHrtfData[1] = {};
]])
add_library(kagami_steam_audio STATIC ${_kagami_phonon_sources}
    "${kagami_pffft_SOURCE_DIR}/pffft.c" "${kagami_pffft_SOURCE_DIR}/pffft_common.c"
    "${_kagami_generated}/steam_audio/no_default_hrtf.cpp")
target_include_directories(kagami_steam_audio SYSTEM PUBLIC "${_kagami_phonon_dir}"
                                                            "${kagami_pffft_SOURCE_DIR}")
target_compile_definitions(kagami_steam_audio PUBLIC IPL_DISABLE_SOFA
    PRIVATE $<$<CXX_COMPILER_ID:MSVC>:_USE_MATH_DEFINES;NOMINMAX>)
target_compile_features(kagami_steam_audio PRIVATE cxx_std_17)
# Optimized in debug builds too: without it 64 voices do not keep up with a device.
target_compile_options(kagami_steam_audio PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/O2,-w;-O2>)

# --- Opus 1.6.1 (BSD-3-Clause) and dr_wav 0.14.6 (public domain or MIT-0), cooked sounds ---------
# Approved 2026-12-23 (docs/audio.md §6). engine/audio decodes Opus; only the cooker encodes it and
# reads WAV files. The machine-learning extensions of Opus (DRED, OSCE) stay off.
set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE INTERNAL "")
set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE INTERNAL "")
FetchContent_Declare(kagami_opus
    URL "https://github.com/xiph/opus/archive/refs/tags/v1.6.1.tar.gz"
    DOWNLOAD_NAME "opus-1.6.1.tar.gz"
    URL_HASH SHA256=bf0b97ec7a65890b8db90ef94c4d6c18de12584c3085031953a10986f5917745
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    EXCLUDE_FROM_ALL SYSTEM)
FetchContent_Declare(kagami_dr_libs
    URL "https://github.com/mackron/dr_libs/archive/refs/tags/wav-0.14.6.tar.gz"
    URL_HASH SHA256=8497d58110bb0e4cac07a012ead1602b5e0deef37506ace34f5d7e6523586fc5
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_headers_only)
FetchContent_MakeAvailable(kagami_opus kagami_dr_libs)
# Optimized in debug builds too, for the same reason as Steam Audio.
target_compile_options(opus PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/O2,-w;-O2>)
file(CONFIGURE OUTPUT "${_kagami_generated}/dr_wav_impl.c" CONTENT [[
/* Generated by cmake/KagamiDependencies.cmake. dr_wav implementation unit. */
#define DR_WAV_IMPLEMENTATION
#include <dr_wav.h>
]])
add_library(kagami_dr_wav STATIC "${_kagami_generated}/dr_wav_impl.c")
target_include_directories(kagami_dr_wav SYSTEM PUBLIC "${kagami_dr_libs_SOURCE_DIR}")
# Memory-only I/O: file access goes through the engine (Charter §5).
target_compile_definitions(kagami_dr_wav PUBLIC DR_WAV_NO_STDIO)

# --- Luau 0.748 (MIT), sandboxed gameplay scripting (Charter §19, Phase 6) ----------------------
# Only Luau.VM and Luau.Compiler are linked; EXCLUDE_FROM_ALL keeps the CLI, analysis and code
# generation targets out of the default build. Approved 2026-12-09.
foreach(_option IN ITEMS LUAU_BUILD_CLI LUAU_BUILD_TESTS LUAU_BUILD_WEB LUAU_WERROR
                         LUAU_BUILD_SHARED)
    set(${_option} OFF CACHE BOOL "" FORCE)
endforeach()
FetchContent_Declare(kagami_luau
    URL "https://github.com/luau-lang/luau/archive/refs/tags/0.748.tar.gz"
    URL_HASH SHA256=810b13d1480a7a2efa66fe356d7e551d2ba3548823a69a4df5a6597f2beb35e5
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    EXCLUDE_FROM_ALL
    SYSTEM)
FetchContent_MakeAvailable(kagami_luau)
if(MINGW)
    # Luau marks internals visibility("hidden"), which PE targets ignore (-Wattributes), and
    # uses C99 printf length modifiers that MinGW's format checker does not know (-Wformat).
    foreach(_target IN ITEMS Luau.VM Luau.Compiler Luau.Ast)
        target_compile_options(${_target} PRIVATE -Wno-attributes -Wno-format)
    endforeach()
endif()

# --- FidelityFX SDK v1.1.4 (MIT): FSR 3.1 upscaler shaders (docs/rendering.md §7.4, Phase 10a) ----
# The last release with the shader sources under the MIT license; later ones are signed binaries.
# Only the headers of the upscaling passes, compiled as Slang by shaders/, are fetched, one by one:
# the archive is 190 MB. Approved 2026-12-24.
set(_kagami_fsr3_dir "${CMAKE_BINARY_DIR}/_deps/kagami_fidelityfx")
set(_kagami_fsr3_commit c6efa6bf7f2027b3ec94f28578bb5965eabb9e55)
foreach(_entry IN ITEMS
        "sdk/LICENSE.txt:82cf74fc23885107c7f69249ac3f1dac55898ff68320eb2c753984cae6b2d78a"
        "sdk/include/FidelityFX/gpu/ffx_common_types.h:a19560f837c09f0c990e98b5925b731135d908e372af41c5895cbfa70cc9e5c8"
        "sdk/include/FidelityFX/gpu/ffx_core.h:e439aa5f516b2d2ebf070ff1d24561f04fa5f00262a2e4f760764a7d07de7997"
        "sdk/include/FidelityFX/gpu/ffx_core_gpu_common.h:0e3c50cb0b4592c051d87e028a1dfa54fbd097942ebb3146964db801dec095d0"
        "sdk/include/FidelityFX/gpu/ffx_core_gpu_common_half.h:d10466cbf027c8c23858a25f8e8cbbbf521d29f373db663c9354221651e9a498"
        "sdk/include/FidelityFX/gpu/ffx_core_hlsl.h:98722d4b1331c437f5aee645e6f12ed722b721f2ffcb0ec523ee817857f394c7"
        "sdk/include/FidelityFX/gpu/ffx_core_portability.h:a7c3a1c213ec083bec401181036cffe7a222af2c430c0bab6bd8c14e83e8a567"
        "sdk/include/FidelityFX/gpu/spd/ffx_spd.h:d276f32ee18948cb053c991f3c8821f9664c93f12cb2483dd2978f333bca67b2"
        "sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_accumulate.h:7212a028c6ff3ca4a76f9d62b7f64f5f5adce0f108067d8995c7bc795234afbc"
        "sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_common.h:4898aa014fef875d3644b9b3bed03f31a963349e17ad553198f87ae8af82cb3f"
        "sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_luma_instability.h:82d13d21e161732e48b267d28906f067a8df306ead5aeeed65a1ef66b3e06003"
        "sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_luma_pyramid.h:fa6eeaf8197b214ee1853d73da3c66cd0c8fc24444a65237b0023bd68f10d887"
        "sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_prepare_inputs.h:acae0499b8805c363c105895afc28fc90e549b38c8bffdcbec1cf9e2f842abb0"
        "sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_prepare_reactivity.h:ddf7a6d9cd6e357328e972e0b654da977edcb2e337c992b06d6256eeae339e03"
        "sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_reproject.h:d2d01ea2f59658e5494414448f11435879bdac871c3ad7c84b951248bc223702"
        "sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_sample.h:e8de656c71b15537ddd891b7485492b7829e6aec1dea96256fbc246c9a7c7366"
        "sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_shading_change.h:13e772ff9bd32244fb990704055040f8dbb945c014cc6f0fdbf553188b300e7e"
        "sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_shading_change_pyramid.h:b1e94d7cbb1b7d6e4556e4a080577a62fde07efbc8379b52223d322ed4b75912"
        "sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_upsample.h:c51f3af61b43fd779a6685202886dbb5dab3bfea989f8b5060c8c9ab4a93207b")
    string(REPLACE ":" ";" _entry "${_entry}")
    list(GET _entry 0 _path)
    list(GET _entry 1 _sha256)
    file(DOWNLOAD
        "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/${_kagami_fsr3_commit}/${_path}"
        "${_kagami_fsr3_dir}/${_path}"
        EXPECTED_HASH SHA256=${_sha256})
endforeach()
set(KAGAMI_FIDELITYFX_SHADER_DIR "${_kagami_fsr3_dir}/sdk/include/FidelityFX/gpu"
    CACHE INTERNAL "FidelityFX shader headers")

# --- SDL_GameControllerDB f95fbc0 (Zlib), gamepad mapping table (Charter §18, Phase 6) -----------
# Data only: the mapping text file is downloaded and parsed by engine/platform. Approved 2026-12-09.
set(KAGAMI_GAMECONTROLLERDB "${CMAKE_BINARY_DIR}/_deps/kagami_gamecontrollerdb/gamecontrollerdb.txt"
    CACHE INTERNAL "Pinned SDL_GameControllerDB mapping file")
file(DOWNLOAD
    "https://raw.githubusercontent.com/mdqinc/SDL_GameControllerDB/f95fbc0590c70bd06015b8d2fe03f55d9e2b821d/gamecontrollerdb.txt"
    "${KAGAMI_GAMECONTROLLERDB}"
    EXPECTED_HASH SHA256=b7f2b1ab1695e4522a4932cdb8b73313e0d3fd61298b5ceb3092a76c81c7b521)
file(DOWNLOAD
    "https://raw.githubusercontent.com/mdqinc/SDL_GameControllerDB/f95fbc0590c70bd06015b8d2fe03f55d9e2b821d/LICENSE"
    "${CMAKE_BINARY_DIR}/_deps/kagami_gamecontrollerdb/LICENSE"
    EXPECTED_HASH SHA256=97f35b302b361680ec1e891e95d2d52097bb95abff361434916d99dc1305f127)

# --- Text stack (Charter §14.3, Phase 8): HarfBuzz, SheenBidi, msdfgen core ------------------
# Approved 2026-12-15. Built from source with each library's defaults, outside the first-party
# warning policy, and linked privately by engine/render_2d only. No FreeType, glib, ICU or PNG:
# glyph outlines come from HarfBuzz's hb-draw (Charter §14.3).
# HarfBuzz 15.2.0 (Old MIT; src/ms-use data MIT): shaping and outlines, one amalgamated unit.
FetchContent_Declare(kagami_harfbuzz
    URL "https://github.com/harfbuzz/harfbuzz/releases/download/15.2.0/harfbuzz-15.2.0.tar.xz"
    URL_HASH SHA256=e2ec49090744383cdbe7df808c1cedaafba06a97be8dc4211fe546ba585f12cb
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_sources_only)
# SheenBidi v3.0.0 (Apache-2.0): the Unicode bidirectional algorithm, which HarfBuzz leaves out.
FetchContent_Declare(kagami_sheenbidi
    URL "https://github.com/Tehreer/SheenBidi/archive/refs/tags/v3.0.0.tar.gz"
    URL_HASH SHA256=86c56014034739ba39a24c23eb00323b0bf6f737354f665786015fca842af786
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_sources_only)
# msdfgen v1.13.1 (MIT): multi-channel signed distance fields, core only (no ext/, no Skia).
FetchContent_Declare(kagami_msdfgen
    URL "https://github.com/Chlumsky/msdfgen/archive/refs/tags/v1.13.1.tar.gz"
    URL_HASH SHA256=ad381b09ef61af235690ea96eefafd01fd35f5163bcb6ad73db7904997675b71
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_sources_only)
# libunibreak 8.0.1 (zlib): UAX #14 and #29, approved 2026-12-16 (docs/ui.md §4.3).
FetchContent_Declare(kagami_libunibreak
    URL "https://codeload.github.com/adah1972/libunibreak/tar.gz/refs/tags/libunibreak_8_0_1"
    URL_HASH SHA256=96e9074daf1f45ae9ddf461b5a9801991a6fe8b2025ea786486e0e023c34a2c5
    DOWNLOAD_NAME "libunibreak-8.0.1.tar.gz"
    DOWNLOAD_EXTRACT_TIMESTAMP ON
    SOURCE_SUBDIR _kagami_sources_only)
FetchContent_MakeAvailable(kagami_harfbuzz kagami_sheenbidi kagami_msdfgen kagami_libunibreak)

set(KAGAMI_LIBUNIBREAK_DIR "${kagami_libunibreak_SOURCE_DIR}/src")
set(_kagami_unibreak_sources unibreakbase.c unibreakdef.c linebreak.c linebreakdata.c
    linebreakdef.c eastasianwidthdef.c emojidef.c graphemebreak.c)
list(TRANSFORM _kagami_unibreak_sources PREPEND "${KAGAMI_LIBUNIBREAK_DIR}/")
add_library(kagami_libunibreak STATIC ${_kagami_unibreak_sources})
target_include_directories(kagami_libunibreak SYSTEM PUBLIC "${KAGAMI_LIBUNIBREAK_DIR}")

add_library(kagami_harfbuzz STATIC "${kagami_harfbuzz_SOURCE_DIR}/src/harfbuzz.cc")
target_include_directories(kagami_harfbuzz SYSTEM PUBLIC "${kagami_harfbuzz_SOURCE_DIR}/src")
target_compile_features(kagami_harfbuzz PRIVATE cxx_std_17)
# The amalgamated unit exceeds MSVC's default object-file section limit (C1128).
target_compile_options(kagami_harfbuzz PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/bigobj>)

add_library(kagami_sheenbidi STATIC "${kagami_sheenbidi_SOURCE_DIR}/Source/SheenBidi.c")
target_include_directories(kagami_sheenbidi SYSTEM PUBLIC "${kagami_sheenbidi_SOURCE_DIR}/Headers")
target_include_directories(kagami_sheenbidi PRIVATE "${kagami_sheenbidi_SOURCE_DIR}/Source")
target_compile_definitions(kagami_sheenbidi PUBLIC SB_CONFIG_UNITY)

# The configure step msdfgen's own CMake would run: a static build exports nothing.
file(CONFIGURE OUTPUT "${_kagami_generated}/msdfgen/msdfgen/msdfgen-config.h" CONTENT [[
/* Generated by cmake/KagamiDependencies.cmake for a static msdfgen core build. */
#pragma once
#define MSDFGEN_PUBLIC
#define MSDFGEN_EXT_PUBLIC
#define MSDFGEN_VERSION 1.13.1
#define MSDFGEN_VERSION_MAJOR 1
#define MSDFGEN_VERSION_MINOR 13
#define MSDFGEN_VERSION_REVISION 1
#define MSDFGEN_COPYRIGHT_YEAR 2026
]])
file(GLOB _kagami_msdfgen_sources "${kagami_msdfgen_SOURCE_DIR}/core/*.cpp")
add_library(kagami_msdfgen STATIC ${_kagami_msdfgen_sources})
target_include_directories(kagami_msdfgen SYSTEM PUBLIC "${kagami_msdfgen_SOURCE_DIR}"
                                                         "${_kagami_generated}/msdfgen")
target_compile_features(kagami_msdfgen PRIVATE cxx_std_17)

# liburing 2.15 (MIT option), released 2026-06-29 and approved for Phase 7b.
# Only the C library units below are compiled. The configure script probes libc headers and
# generates compatibility headers. Upstream test and example targets are excluded.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    FetchContent_Declare(kagami_liburing
        URL "https://codeload.github.com/axboe/liburing/tar.gz/refs/tags/liburing-2.15"
        URL_HASH SHA256=8d052f2622dcb3678cbaee5ff582a87572672a6c0a56533cdda5b65cb636120a
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR _kagami_sources_only)
    FetchContent_MakeAvailable(kagami_liburing)
    set(_kagami_uring_dir "${kagami_liburing_BINARY_DIR}/configured")
    # Again only when the compilers or the archive change, not at every reconfigure.
    set(_kagami_uring_key "${CMAKE_C_COMPILER};${CMAKE_C_COMPILER_VERSION};${CMAKE_CXX_COMPILER};${CMAKE_CXX_COMPILER_VERSION};${kagami_liburing_SOURCE_DIR};2.15")
    set(_kagami_uring_stamp "${_kagami_uring_dir}/kagami_configured.txt")
    set(_kagami_uring_done "")
    if(EXISTS "${_kagami_uring_stamp}")
        file(READ "${_kagami_uring_stamp}" _kagami_uring_done)
    endif()
    if(NOT _kagami_uring_done STREQUAL _kagami_uring_key)
        file(MAKE_DIRECTORY "${_kagami_uring_dir}")
        file(COPY "${kagami_liburing_SOURCE_DIR}/src" "${kagami_liburing_SOURCE_DIR}/configure"
             "${kagami_liburing_SOURCE_DIR}/Makefile.common"
             "${kagami_liburing_SOURCE_DIR}/liburing.spec" DESTINATION "${_kagami_uring_dir}")
        execute_process(
            COMMAND sh ./configure --use-libc "--cc=${CMAKE_C_COMPILER}" "--cxx=${CMAKE_CXX_COMPILER}"
            WORKING_DIRECTORY "${_kagami_uring_dir}"
            OUTPUT_VARIABLE _kagami_uring_config
            ERROR_VARIABLE _kagami_uring_config_error
            RESULT_VARIABLE _kagami_uring_result)
        if(NOT _kagami_uring_result EQUAL 0)
            message(FATAL_ERROR "liburing configure failed:\n${_kagami_uring_config}\n${_kagami_uring_config_error}")
        endif()
        file(WRITE "${_kagami_uring_stamp}" "${_kagami_uring_key}")
    endif()
    add_library(kagami_liburing STATIC
        "${_kagami_uring_dir}/src/setup.c"
        "${_kagami_uring_dir}/src/queue.c"
        "${_kagami_uring_dir}/src/register.c"
        "${_kagami_uring_dir}/src/syscall.c"
        "${_kagami_uring_dir}/src/version.c")
    target_include_directories(kagami_liburing SYSTEM PUBLIC "${_kagami_uring_dir}/src/include")
    target_compile_definitions(kagami_liburing PRIVATE
        LIBURING_INTERNAL _GNU_SOURCE _LARGEFILE_SOURCE _FILE_OFFSET_BITS=64)
    target_compile_options(kagami_liburing PRIVATE -include "${_kagami_uring_dir}/config-host.h")
endif()

# Dear ImGui 1.93.1 (MIT), released 2026-11-26, approved 2026-12-15: the debug overlay only.
if(KAGAMI_DEBUG_OVERLAY)
    FetchContent_Declare(kagami_imgui
        URL "https://github.com/ocornut/imgui/archive/refs/tags/v1.93.1.tar.gz"
        URL_HASH SHA256=ab054563b427b32d3096a1bd975813d355aaabecfeb537f13cfda9d1dedfe2af
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SOURCE_SUBDIR _kagami_sources_only)
    FetchContent_MakeAvailable(kagami_imgui)
    set(_kagami_imgui_dir "${kagami_imgui_SOURCE_DIR}")
    add_library(kagami_imgui STATIC
        "${_kagami_imgui_dir}/imgui.cpp"
        "${_kagami_imgui_dir}/imgui_demo.cpp" # The style editor imgui.cpp refers to; empty here.
        "${_kagami_imgui_dir}/imgui_draw.cpp"
        "${_kagami_imgui_dir}/imgui_tables.cpp"
        "${_kagami_imgui_dir}/imgui_widgets.cpp")
    target_include_directories(kagami_imgui SYSTEM PUBLIC "${_kagami_imgui_dir}")
    target_compile_features(kagami_imgui PRIVATE cxx_std_17)
    # No shell, files or system input method; 32-bit indices, as the overlay's shader reads them.
    target_compile_definitions(kagami_imgui PUBLIC
        "ImDrawIdx=unsigned int"
        IMGUI_DISABLE_OBSOLETE_FUNCTIONS
        IMGUI_DISABLE_DEMO_WINDOWS
        IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS
        IMGUI_DISABLE_FILE_FUNCTIONS
        IMGUI_DISABLE_WIN32_FUNCTIONS)
endif()
