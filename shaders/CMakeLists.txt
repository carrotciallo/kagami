# SPDX-License-Identifier: Apache-2.0
# Renderer pass modules (Charter §7.5): compiled offline with the pinned Slang compiler into
# ${CMAKE_CURRENT_BINARY_DIR}/spirv, which callers pass to kagami::renderer::RendererDesc.

# Only the four BSDF-heavy passes get a second material class (docs/rendering.md §3.1).
set(_lighting direct_light.slang cache.slang gi_trace.slang spec_trace.slang glass_quick.slang)
kagami_add_slang_spirv(kagami_base_lighting
    SOURCES ${_lighting}
    LINK common/base.slang
    INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")

set(_editor_shaders)
if(NOT KAGAMI_SHIPPING)
    list(APPEND _editor_shaders solid.slang)
endif()

kagami_add_slang_spirv(kagami_shaders
    SOURCES
        skin.slang
        instance_cull.slang
        meshlet_cull.slang
        hiz.slang
        resolve.slang
        ${_editor_shaders}
        ${_lighting}
        subsurface.slang
        toon.slang
        di_presample.slang
        light_compose.slang
        accumulate.slang
        glass_fill.slang
        translucent.slang
        translucent_composite.slang
        taau.slang
        output.slang
        exposure.slang
        acoustics.slang
        pick.slang
        bsdf_luts.slang
        reference_pt.slang
        sky.slang
        froxel_fog.slang
        light_shafts.slang
        bloom.slang
        dof.slang
        motion_blur.slang
        tsnc_decode.slang
        network.slang
        native.slang
        light_way.slang
    INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")

# Single-entry stage modules for the mesh-shading pipelines (#148, #231).
set(_stage_targets)
foreach(_entry IN ITEMS meshMain meshMaskedMain meshTranslucentMain
                       fragmentMain fragmentMaskedMain fragmentTranslucentMain)
    kagami_add_slang_spirv(kagami_visbuffer_${_entry}
        SOURCES visbuffer.slang
        ENTRY ${_entry}
        INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")
    list(APPEND _stage_targets kagami_visbuffer_${_entry})
endforeach()
foreach(_entry IN ITEMS particleMeshMain particleFragmentMain)
    kagami_add_slang_spirv(kagami_particles_${_entry}
        SOURCES particles.slang
        ENTRY ${_entry}
        INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")
    list(APPEND _stage_targets kagami_particles_${_entry})
endforeach()
foreach(_entry IN ITEMS uiMeshMain uiFragmentMain)
    kagami_add_slang_spirv(kagami_ui_quads_${_entry}
        SOURCES ui_quads.slang
        ENTRY ${_entry}
        INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")
    list(APPEND _stage_targets kagami_ui_quads_${_entry})
endforeach()

add_dependencies(kagami_shaders kagami_base_lighting ${_stage_targets})
set(KAGAMI_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/spirv" CACHE INTERNAL "Compiled renderer shaders")
