# SPDX-License-Identifier: Apache-2.0
# G-strip (docs/ui.md §8, docs/shipping.md §8): what must not be in a program that ships. Script mode:
#
#   cmake -DKAGAMI_REQUIRED=<program> [-DKAGAMI_BINARY_DIR=<tree>] [-DKAGAMI_FORBIDDEN=<what>]
#         [-DKAGAMI_PATHS=<directories>] [-DKAGAMI_LIBRARIES=<names> -DKAGAMI_DUMP=<command>]
#         -P cmake/KagamiCheckStrip.cmake
#
# Scans the program, or all programs and libraries of a build tree, for what KAGAMI_FORBIDDEN lists:
# `debug_panel` (the default), `editor`, `solid_view`, `tracy`, `mcp`, `slang`, and `paths` for the
# names of KAGAMI_PATHS. With KAGAMI_LIBRARIES, the program may name no other dynamic libraries;
# KAGAMI_DUMP prints them.

cmake_minimum_required(VERSION 3.30)

if(NOT KAGAMI_FORBIDDEN)
    set(KAGAMI_FORBIDDEN debug_panel)
endif()
# What both log as they start (apps/mirror0/debug_panel.cpp, apps/editor/main.cpp).
set(_name_debug_panel "the debug panel")
set(_regex_debug_panel "F3 shows the debug panel")
set(_name_editor "the editor")
set(_regex_editor "F4 changes between the work view")
set(_name_solid_view "the solid view")
set(_regex_solid_view "kagami_solid_view_pass")
set(_name_tracy "Tracy")
set(_regex_tracy "[Tt]racy")
set(_name_mcp "the MCP server")
set(_regex_mcp "tools/call")
set(_name_slang "the Slang compiler")
set(_regex_slang "slang_create|createGlobalSession")
set(_name_paths "build paths")
string(REGEX REPLACE "([][+.*()^$?|\\])" "\\\\\\1" _regex_paths "${KAGAMI_PATHS}")
string(REPLACE ";" "|" _regex_paths "${_regex_paths}")

if(KAGAMI_BINARY_DIR)
    file(GLOB_RECURSE _files "${KAGAMI_BINARY_DIR}/*")
    # Third-party sources, compiler probes and object directories are not build products.
    list(FILTER _files EXCLUDE REGEX "/(_deps|CMakeFiles|\\.cmake)/")
else()
    set(_files "${KAGAMI_REQUIRED}")
endif()

set(_scanned)
set(_violations)
foreach(_file IN LISTS _files)
    # ELF, PE or ar archive (.a and .lib).
    file(READ "${_file}" _magic LIMIT 8 HEX)
    if(NOT _magic MATCHES "^(7f454c46|4d5a|213c617263683e0a)")
        continue()
    endif()
    list(APPEND _scanned "${_file}")
    foreach(_what IN LISTS KAGAMI_FORBIDDEN)
        file(STRINGS "${_file}" _strings REGEX "${_regex_${_what}}" LIMIT_COUNT 1)
        if(_strings)
            string(SUBSTRING "${_strings}" 0 200 _strings)
            list(APPEND _violations "${_name_${_what}} in ${_file}: ${_strings}")
        endif()
    endforeach()
endforeach()

if(NOT KAGAMI_REQUIRED IN_LIST _scanned)
    message(FATAL_ERROR "Strip check did not scan ${KAGAMI_REQUIRED}")
endif()

if(KAGAMI_LIBRARIES)
    execute_process(COMMAND ${KAGAMI_DUMP} "${KAGAMI_REQUIRED}"
        OUTPUT_VARIABLE _dump COMMAND_ERROR_IS_FATAL ANY)
    # "  NEEDED   libc.so.6" of objdump -p, "    KERNEL32.dll" of link /dump /dependents.
    string(REGEX MATCHALL "(NEEDED +[^ \n]+|\n +[A-Za-z0-9_.-]+\\.(dll|DLL))" _lines "${_dump}")
    if(NOT _lines)
        message(FATAL_ERROR "No dynamic libraries found in ${KAGAMI_REQUIRED}")
    endif()
    foreach(_line IN LISTS _lines)
        string(REGEX REPLACE "^(NEEDED|\n)? +" "" _library "${_line}")
        string(TOLOWER "${_library}" _library)
        if(NOT _library IN_LIST KAGAMI_LIBRARIES)
            list(APPEND _violations "the library ${_library}, which is not on the list")
        endif()
    endforeach()
endif()

list(LENGTH _scanned _count)
if(_violations)
    list(JOIN _violations "\n  " _report)
    message(FATAL_ERROR "Strip check found:\n  ${_report}")
endif()
message(STATUS "Strip check passed for ${_count} programs and libraries")
