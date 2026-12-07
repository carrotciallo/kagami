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
