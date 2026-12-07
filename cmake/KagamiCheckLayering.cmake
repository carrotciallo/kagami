# SPDX-License-Identifier: Apache-2.0
# Include-boundary check (Charter §5, AGENTS.md §1.2–1.3). Script mode:
#
#   cmake -DKAGAMI_ROOT=<repo or fixture root> -DKAGAMI_MODULE_MAP=<map.cmake>
#         -P cmake/KagamiCheckLayering.cmake
#
# Include paths are normalized first (backslashes become '/', leading './' is dropped).
# Rules:
#   1. A file under engine/<m>/ may include <kagami/<x>/...> only if x == m or x is a *direct*
#      dependency of m in the declared module map. Transitive access is not granted, so every
#      module names what it uses.
#   2. Every directory under engine/ must be a declared module.
#   3. Vulkan and vendor GPU SDK headers may only be included from engine/rhi/src/.
#   4. No include path may contain a '..' segment (it would bypass rules 1, 3 and 6).
#   5. Files outside engine/ may not include engine/... paths (module internals).
#   6. Public headers of module m live under engine/m/include/kagami/m/.

cmake_minimum_required(VERSION 3.30)

foreach(_var IN ITEMS KAGAMI_ROOT KAGAMI_MODULE_MAP)
    if(NOT DEFINED ${_var})
        message(FATAL_ERROR "${_var} must be defined.")
    endif()
endforeach()
cmake_path(ABSOLUTE_PATH KAGAMI_ROOT NORMALIZE)
include("${KAGAMI_MODULE_MAP}")

set(_violations)
set(_source_exts hpp h hh hxx cpp cc cxx c inl ipp)
list(TRANSFORM _source_exts PREPEND "*." OUTPUT_VARIABLE _source_globs)
set(_gpu_sdk_regex
    "(^|/)(vulkan/|vulkan[a-z_0-9]*\\.h$|volk(/|\\.h$)|vk_mem_alloc\\.h$|vma/|FidelityFX/|ffx_|sl\\.h$|sl_|streamline/|xess(/|_|\\.h$)|nvsdk_ngx|ngx/)")
set(_include_regex "^[ \t]*#[ \t]*include[ \t]*[<\"]([^>\"]+)[>\"]")

# Returns the normalized include paths of a file.
function(_kagami_scan_includes file out_var)
    file(STRINGS "${file}" _lines REGEX "^[ \t]*#[ \t]*include")
    set(_paths)
    foreach(_line IN LISTS _lines)
        if(_line MATCHES "${_include_regex}")
            string(REPLACE "\\" "/" _path "${CMAKE_MATCH_1}")
            string(REGEX REPLACE "^(\\./)+" "" _path "${_path}")
            list(APPEND _paths "${_path}")
        endif()
    endforeach()
    set(${out_var} "${_paths}" PARENT_SCOPE)
endfunction()

# Every first-party source file, skipping layering fixtures when scanning the real repository.
set(_files)
foreach(_root IN ITEMS engine apps tools tests)
    list(TRANSFORM _source_globs PREPEND "${KAGAMI_ROOT}/${_root}/" OUTPUT_VARIABLE _globs)
    file(GLOB_RECURSE _found ${_globs})
    list(APPEND _files ${_found})
endforeach()

# Rule 2 (and module discovery).
file(GLOB _engine_dirs LIST_DIRECTORIES true "${KAGAMI_ROOT}/engine/*")
foreach(_dir IN LISTS _engine_dirs)
    if(IS_DIRECTORY "${_dir}")
        cmake_path(GET _dir FILENAME _module)
        if(NOT _module IN_LIST KAGAMI_MODULES)
            list(APPEND _violations "engine/${_module}: directory is not a declared module")
        endif()
    endif()
endforeach()

foreach(_file IN LISTS _files)
    file(RELATIVE_PATH _rel "${KAGAMI_ROOT}" "${_file}")
    if(_rel MATCHES "^tests/layering/fixtures/")
        continue()
    endif()

    set(_module "")
    if(_rel MATCHES "^engine/([^/]+)/")
        set(_module "${CMAKE_MATCH_1}")
        if(NOT _module IN_LIST KAGAMI_MODULES)
            continue() # reported by rule 2
        endif()
        # Rule 6.
        if(_rel MATCHES "^engine/${_module}/include/" AND
           NOT _rel MATCHES "^engine/${_module}/include/kagami/${_module}/")
            list(APPEND _violations
                "${_rel}: public headers must live under engine/${_module}/include/kagami/${_module}/")
        endif()
    endif()

    _kagami_scan_includes("${_file}" _paths)
    foreach(_path IN LISTS _paths)
        # Rule 4.
        if(_path MATCHES "(^|/)\\.\\.(/|$)")
            list(APPEND _violations "${_rel}: include \"${_path}\" uses a '..' path segment")
            continue()
        endif()
        # Rule 1.
        if(_module AND _path MATCHES "(^|/)kagami/([A-Za-z0-9_]+)/")
            set(_target "${CMAKE_MATCH_2}")
            if(NOT _target STREQUAL _module AND NOT _target IN_LIST KAGAMI_MODULE_${_module}_DEPS)
                list(APPEND _violations
                    "${_rel}: '${_module}' may not include <${_path}> (not a declared dependency)")
            endif()
        endif()
        # Rule 5.
        if(NOT _module AND _path MATCHES "^engine/")
            list(APPEND _violations "${_rel}: <${_path}> reaches into engine module internals")
        endif()
        # Rule 3.
        if(_path MATCHES "${_gpu_sdk_regex}" AND NOT _rel MATCHES "^engine/rhi/src/")
            list(APPEND _violations "${_rel}: <${_path}> may only be included from engine/rhi/src/")
        endif()
    endforeach()
endforeach()

if(_violations)
    list(REMOVE_DUPLICATES _violations)
    list(JOIN _violations "\n  " _report)
    message(FATAL_ERROR "Layering check failed:\n  ${_report}")
endif()
message(STATUS "Layering check passed for ${KAGAMI_ROOT}")
