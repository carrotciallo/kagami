# SPDX-License-Identifier: Apache-2.0
# G-strip (docs/ui.md §8): no built program or library may contain Dear ImGui. Script mode:
#
#   cmake -DKAGAMI_BINARY_DIR=<build tree> -DKAGAMI_REQUIRED=<path of a program that must be scanned>
#         -P cmake/KagamiCheckStrip.cmake

cmake_minimum_required(VERSION 3.30)

file(GLOB_RECURSE _files "${KAGAMI_BINARY_DIR}/*")
# Third-party sources, compiler probes and per-target object directories are not build products.
list(FILTER _files EXCLUDE REGEX "/(_deps|CMakeFiles|\\.cmake)/")

set(_scanned)
set(_violations)
foreach(_file IN LISTS _files)
    # ELF, PE or ar archive (.a and .lib).
    file(READ "${_file}" _magic LIMIT 8 HEX)
    if(NOT _magic MATCHES "^(7f454c46|4d5a|213c617263683e0a)")
        continue()
    endif()
    list(APPEND _scanned "${_file}")
    file(STRINGS "${_file}" _strings REGEX "[Ii]m[Gg]ui" LIMIT_COUNT 1)
    if(_strings)
        list(APPEND _violations "${_file}: ${_strings}")
    endif()
endforeach()

if(NOT KAGAMI_REQUIRED IN_LIST _scanned)
    message(FATAL_ERROR "Strip check did not scan ${KAGAMI_REQUIRED}")
endif()
list(LENGTH _scanned _count)
if(_violations)
    list(JOIN _violations "\n  " _report)
    message(FATAL_ERROR "Strip check found Dear ImGui in:\n  ${_report}")
endif()
message(STATUS "Strip check passed for ${_count} programs and libraries")
