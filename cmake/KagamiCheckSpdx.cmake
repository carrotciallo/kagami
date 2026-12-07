# SPDX-License-Identifier: Apache-2.0
# Verifies that every first-party source file starts with an Apache-2.0 SPDX identifier
# (AGENTS.md §2). Script mode:
#
#   cmake -DKAGAMI_ROOT=<repo root> -P cmake/KagamiCheckSpdx.cmake

cmake_minimum_required(VERSION 3.30)

if(NOT DEFINED KAGAMI_ROOT)
    message(FATAL_ERROR "KAGAMI_ROOT must be defined.")
endif()

set(_dirs engine shaders tools apps tests cmake)
set(_patterns "*.hpp" "*.h" "*.hh" "*.hxx" "*.cpp" "*.cc" "*.cxx" "*.c" "*.inl" "*.ipp" "*.slang" "*.cmake" "*.sh"
              "CMakeLists.txt")

set(_files "${KAGAMI_ROOT}/CMakeLists.txt")
foreach(_dir IN LISTS _dirs)
    list(TRANSFORM _patterns PREPEND "${KAGAMI_ROOT}/${_dir}/" OUTPUT_VARIABLE _globs)
    file(GLOB_RECURSE _found ${_globs})
    list(APPEND _files ${_found})
endforeach()

set(_missing)
foreach(_file IN LISTS _files)
    file(STRINGS "${_file}" _head LIMIT_COUNT 3)
    if(NOT _head MATCHES "SPDX-License-Identifier: Apache-2\\.0")
        file(RELATIVE_PATH _rel "${KAGAMI_ROOT}" "${_file}")
        list(APPEND _missing "${_rel}")
    endif()
endforeach()

list(LENGTH _files _count)
if(_missing)
    list(JOIN _missing "\n  " _report)
    message(FATAL_ERROR "Missing 'SPDX-License-Identifier: Apache-2.0' header:\n  ${_report}")
endif()
message(STATUS "SPDX check passed (${_count} files)")
