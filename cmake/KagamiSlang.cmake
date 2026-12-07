# SPDX-License-Identifier: Apache-2.0
# Slang -> SPIR-V 1.6 compilation with the pinned compiler (AGENTS.md §4.2, Charter §5).
#
# Every shader is compiled with scalar layout and row-major matrices so that GPU data matches the
# C++ mirrors in engine/shader_lib bit for bit. Warnings are errors.

set(KAGAMI_SLANG_FLAGS
    -target spirv
    -profile spirv_1_6
    -fvk-use-scalar-layout
    -matrix-layout-row-major
    -warnings-as-errors all)

# kagami_add_slang_spirv(<target> SOURCES <file.slang>... [INCLUDE_DIRS <dir>...])
# Creates <target>, which compiles each source into ${CMAKE_CURRENT_BINARY_DIR}/spirv/<name>.spv.
# The output path of each source is available as the target property KAGAMI_SPIRV_<name>.
function(kagami_add_slang_spirv target)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "" "SOURCES;INCLUDE_DIRS")
    if(NOT arg_SOURCES)
        message(FATAL_ERROR "kagami_add_slang_spirv(${target}): SOURCES is required.")
    endif()

    set(_include_flags "-I" "${PROJECT_SOURCE_DIR}/engine/shader_lib/include")
    foreach(_dir IN LISTS arg_INCLUDE_DIRS)
        list(APPEND _include_flags "-I" "${_dir}")
    endforeach()

    set(_outputs)
    set(_properties)
    foreach(_source IN LISTS arg_SOURCES)
        cmake_path(ABSOLUTE_PATH _source BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                   OUTPUT_VARIABLE _source_abs)
        cmake_path(GET _source_abs STEM _name)
        set(_output "${CMAKE_CURRENT_BINARY_DIR}/spirv/${_name}.spv")
        add_custom_command(
            OUTPUT "${_output}"
            COMMAND "${KAGAMI_SLANGC}" "${_source_abs}" ${KAGAMI_SLANG_FLAGS} ${_include_flags}
                    -depfile "${_output}.d" -o "${_output}"
            DEPENDS "${_source_abs}" "${KAGAMI_SLANGC}"
            DEPFILE "${_output}.d"
            COMMENT "Slang -> SPIR-V: ${_name}"
            VERBATIM)
        list(APPEND _outputs "${_output}")
        list(APPEND _properties KAGAMI_SPIRV_${_name} "${_output}")
    endforeach()

    add_custom_target(${target} ALL DEPENDS ${_outputs})
    set_target_properties(${target} PROPERTIES ${_properties})
endfunction()
