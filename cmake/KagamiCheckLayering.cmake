# SPDX-License-Identifier: Apache-2.0
# Include-boundary check (Charter §5, AGENTS.md §1.2–1.3). Script mode:
#
#   cmake -DKAGAMI_ROOT=<repo or fixture root> -DKAGAMI_MODULE_MAP=<map.cmake>
#         -P cmake/KagamiCheckLayering.cmake
#
# Rules:
#   1. A file under engine/<m>/ may include <kagami/<x>/...> only if x == m or x is a transitive
#      dependency of m in the declared module map.
#   2. Every directory under engine/ must be a declared module.
#   3. Vulkan and vendor GPU SDK headers may only be included from engine/rhi/src/.

cmake_minimum_required(VERSION 3.30)

foreach(_var IN ITEMS KAGAMI_ROOT KAGAMI_MODULE_MAP)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "${_var} must be defined.")
    endif()
endforeach()
cmake_path(ABSOLUTE_PATH KAGAMI_ROOT NORMALIZE)
include("${KAGAMI_MODULE_MAP}")

# Transitive dependency closure for every module.
foreach(_module IN LISTS KAGAMI_MODULES)
    set(_closure "${KAGAMI_MODULE_${_module}_DEPS}")
    set(_frontier "${_closure}")
    while(_frontier)
        list(POP_FRONT _frontier _next)
        foreach(_dep IN LISTS KAGAMI_MODULE_${_next}_DEPS)
            if(NOT _dep IN_LIST _closure)
                list(APPEND _closure ${_dep})
                list(APPEND _frontier ${_dep})
            endif()
        endforeach()
    endwhile()
    set(_closure_${_module} "${_closure}")
endforeach()

set(_violations)
set(_source_globs "*.hpp" "*.h" "*.cpp" "*.inl" "*.ipp")
set(_gpu_sdk_regex "^(vulkan/|vulkan\\.h$|volk\\.h$|vk_mem_alloc\\.h$|sl\\.h$|sl_|ffx_|xess/|nvsdk_ngx)")
set(_include_regex "^[ \t]*#[ \t]*include[ \t]*[<\"]([^>\"]+)[>\"]")

function(_kagami_scan_includes file out_var)
    file(STRINGS "${file}" _lines REGEX "^[ \t]*#[ \t]*include")
    set(_paths)
    foreach(_line IN LISTS _lines)
        if(_line MATCHES "${_include_regex}")
            list(APPEND _paths "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    set(${out_var} "${_paths}" PARENT_SCOPE)
endfunction()

# Rules 1 and 2: engine modules.
file(GLOB _engine_dirs LIST_DIRECTORIES true "${KAGAMI_ROOT}/engine/*")
foreach(_dir IN LISTS _engine_dirs)
    if(NOT IS_DIRECTORY "${_dir}")
        continue()
    endif()
    cmake_path(GET _dir FILENAME _module)
    if(NOT _module IN_LIST KAGAMI_MODULES)
        list(APPEND _violations "engine/${_module}: directory is not a declared module")
        continue()
    endif()
    list(TRANSFORM _source_globs PREPEND "${_dir}/" OUTPUT_VARIABLE _globs)
    file(GLOB_RECURSE _files ${_globs})
    foreach(_file IN LISTS _files)
        file(RELATIVE_PATH _rel "${KAGAMI_ROOT}" "${_file}")
        _kagami_scan_includes("${_file}" _paths)
        foreach(_path IN LISTS _paths)
            if(_path MATCHES "^kagami/([A-Za-z0-9_]+)/")
                set(_target "${CMAKE_MATCH_1}")
                if(NOT _target STREQUAL _module AND NOT _target IN_LIST _closure_${_module})
                    list(APPEND _violations
                        "${_rel}: '${_module}' may not include <${_path}> (not a declared dependency)")
                endif()
            endif()
        endforeach()
    endforeach()
endforeach()

# Rule 3: GPU SDK headers anywhere outside engine/rhi/src/.
set(_sdk_roots engine apps tools tests)
foreach(_root IN LISTS _sdk_roots)
    list(TRANSFORM _source_globs PREPEND "${KAGAMI_ROOT}/${_root}/" OUTPUT_VARIABLE _globs)
    file(GLOB_RECURSE _files ${_globs})
    foreach(_file IN LISTS _files)
        file(RELATIVE_PATH _rel "${KAGAMI_ROOT}" "${_file}")
        if(_rel MATCHES "^engine/rhi/src/" OR _rel MATCHES "^tests/layering/fixtures/")
            continue()
        endif()
        _kagami_scan_includes("${_file}" _paths)
        foreach(_path IN LISTS _paths)
            if(_path MATCHES "${_gpu_sdk_regex}")
                list(APPEND _violations
                    "${_rel}: <${_path}> may only be included from engine/rhi/src/")
            endif()
        endforeach()
    endforeach()
endforeach()

if(_violations)
    list(JOIN _violations "\n  " _report)
    message(FATAL_ERROR "Layering check failed:\n  ${_report}")
endif()
message(STATUS "Layering check passed for ${KAGAMI_ROOT}")
