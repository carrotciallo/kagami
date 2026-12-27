# SPDX-License-Identifier: Apache-2.0
# Slang -> SPIR-V 1.6 compilation with the pinned compiler (AGENTS.md §4.2, Charter §5).
#
# Every shader is compiled with scalar layout and row-major matrices so that GPU data matches the
# C++ mirrors in engine/shader_lib bit for bit. Warnings are errors.

# Capabilities shaders may use beyond the base spirv_1_6 profile. Declaring them only widens what
# Slang accepts without an "implicitly upgraded profile" warning; the emitted module still lists
# only the capabilities a shader actually uses, and the validation layers reject any whose device
# feature the RHI does not enable. The texture-related atoms are what Slang attaches to every
# Texture2D method set, so they are needed even when a shader only calls SampleLevel().
set(KAGAMI_SLANG_CAPABILITIES
    spvRayQueryKHR spvMeshShadingEXT spvDerivativeControl spvImageQuery spvImageGatherExtended
    spvSparseResidency spvMinLod spvFragmentFullyCoveredEXT SPV_GOOGLE_user_type
    subgroup_basic subgroup_ballot subgroup_arithmetic)
list(JOIN KAGAMI_SLANG_CAPABILITIES "+" _kagami_slang_capabilities)

# -fvk-use-entrypoint-name keeps source entry-point names; otherwise a single-entry module is
# renamed to "main" while multi-entry modules keep theirs.
set(KAGAMI_SLANG_FLAGS
    -target spirv
    -profile spirv_1_6
    -capability ${_kagami_slang_capabilities}
    -fvk-use-scalar-layout
    -fvk-use-entrypoint-name
    -matrix-layout-row-major
    -warnings-as-errors all)

# kagami_add_slang_spirv(<target> SOURCES <file.slang>... [INCLUDE_DIRS <dir>...] [LINK <file.slang>]
#                        [ENTRY <name>] [CAPABILITIES <atom>...])
# LINK supplies link-time constants and appends the module stem to the output name.
# ENTRY compiles only that entry point and appends "_<name>" to the output name. NVIDIA's driver
# (580.82.07) does not pass the task payload to a mesh stage whose module holds several
# TaskPayloadWorkgroupEXT variables (#148), and Intel's Windows driver (32.0.101.9261 on Arc B580)
# crashes inside its shader compiler when a mesh pipeline loads a multi-entry module (#231), so
# every stage of a mesh pipeline uses a single-entry module.
# CAPABILITIES widens the profile for these sources only. spvCooperativeMatrixKHR belongs here, not
# in KAGAMI_SLANG_CAPABILITIES: declaring it makes Slang emit the Vulkan memory model for every
# module, which changes the SPIR-V of all shaders and needs a device feature the RHI enables only
# with OptionalFeatures::cooperativeMatrix.
# Creates <target>, which compiles each source into
# ${CMAKE_CURRENT_BINARY_DIR}/spirv/<relative dir>/<name>.spv, where <name> drops only the final
# .slang extension, so rt/cull.slang and vis/cull.slang (or pass.vert.slang and pass.frag.slang)
# never collide. The output path is the target property KAGAMI_SPIRV_<id>, with <id> the
# relative path without extension and '/' or '.' replaced by '_'.
function(kagami_add_slang_spirv target)
    cmake_parse_arguments(PARSE_ARGV 1 arg "" "LINK;ENTRY" "SOURCES;INCLUDE_DIRS;CAPABILITIES")
    if(NOT arg_SOURCES)
        message(FATAL_ERROR "kagami_add_slang_spirv(${target}): SOURCES is required.")
    endif()

    set(_include_flags "-I" "${PROJECT_SOURCE_DIR}/engine/shader_lib/include")
    foreach(_dir IN LISTS arg_INCLUDE_DIRS)
        list(APPEND _include_flags "-I" "${_dir}")
    endforeach()

    if(arg_LINK)
        cmake_path(ABSOLUTE_PATH arg_LINK BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
        cmake_path(GET arg_LINK STEM LAST_ONLY _variant)
    endif()

    set(_entry_flags)
    if(arg_ENTRY)
        set(_entry_flags -entry "${arg_ENTRY}")
    endif()

    set(_capability_flags)
    if(arg_CAPABILITIES)
        list(JOIN arg_CAPABILITIES "+" _extra_capabilities)
        set(_capability_flags -capability "${_extra_capabilities}")
    endif()

    set(_outputs)
    set(_properties)
    set(_ids)
    foreach(_source IN LISTS arg_SOURCES)
        cmake_path(ABSOLUTE_PATH _source BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                   OUTPUT_VARIABLE _source_abs)
        cmake_path(RELATIVE_PATH _source_abs BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                   OUTPUT_VARIABLE _relative)
        if(_relative MATCHES "^\\.\\./")
            message(FATAL_ERROR "kagami_add_slang_spirv: ${_source} is outside ${CMAKE_CURRENT_SOURCE_DIR}.")
        endif()
        cmake_path(REMOVE_EXTENSION _relative LAST_ONLY OUTPUT_VARIABLE _name)
        if(arg_LINK)
            string(APPEND _name "_${_variant}")
        endif()
        if(arg_ENTRY)
            string(APPEND _name "_${arg_ENTRY}")
        endif()
        string(REGEX REPLACE "[/.]" "_" _id "${_name}")
        if(_id IN_LIST _ids)
            message(FATAL_ERROR "kagami_add_slang_spirv: duplicate shader id '${_id}'.")
        endif()
        list(APPEND _ids "${_id}")
        set(_output "${CMAKE_CURRENT_BINARY_DIR}/spirv/${_name}.spv")
        cmake_path(GET _output PARENT_PATH _output_dir)
        add_custom_command(
            OUTPUT "${_output}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${_output_dir}"
            COMMAND "${KAGAMI_SLANGC}" "${_source_abs}" ${arg_LINK} ${_entry_flags}
                    ${KAGAMI_SLANG_FLAGS} ${_capability_flags} ${_include_flags}
                    -depfile "${_output}.d" -o "${_output}"
            DEPENDS "${_source_abs}" ${arg_LINK} "${KAGAMI_SLANGC}"
            DEPFILE "${_output}.d"
            COMMENT "Slang -> SPIR-V: ${_name}"
            VERBATIM)
        list(APPEND _outputs "${_output}")
        list(APPEND _properties KAGAMI_SPIRV_${_id} "${_output}")
    endforeach()

    add_custom_target(${target} ALL DEPENDS ${_outputs})
    set_target_properties(${target} PROPERTIES ${_properties})
endfunction()
