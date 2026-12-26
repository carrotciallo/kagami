# SPDX-License-Identifier: Apache-2.0
# Renderer pass modules (Charter §7.5): compiled offline with the pinned Slang compiler into
# ${CMAKE_CURRENT_BINARY_DIR}/spirv, which callers pass to kagami::renderer::RendererDesc.

# Only the six BSDF-heavy passes get a second material class (docs/rendering.md §3.1).
set(_lighting di_candidates.slang di_reuse.slang cache.slang gi_trace.slang gi_upsample.slang spec_trace.slang)
kagami_add_slang_spirv(kagami_base_lighting
    SOURCES ${_lighting}
    LINK common/base.slang
    INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")

kagami_add_slang_spirv(kagami_shaders
    SOURCES
        skin.slang
        instance_cull.slang
        hiz.slang
        resolve.slang
        ${_lighting}
        subsurface.slang
        toon.slang
        di_presample.slang
        denoise.slang
        denoise_filter.slang
        accumulate.slang
        translucent.slang
        translucent_composite.slang
        translucent_denoise.slang
        spatial.slang
        taau.slang
        output.slang
        exposure.slang
        acoustics.slang
        pick.slang
        bsdf_luts.slang
        reference_pt.slang
        sky.slang
        froxel_fog.slang
        bloom.slang
        dof.slang
        motion_blur.slang
        vendor_upscale.slang
    INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")

# Single-entry stage modules for the mesh-shading pipelines (#148, #231).
set(_stage_targets)
foreach(_entry IN ITEMS taskMain meshMain meshMaskedMain meshTranslucentMain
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
if(KAGAMI_DEBUG_OVERLAY)
    foreach(_entry IN ITEMS uiTriangleMeshMain uiTriangleFragmentMain)
        kagami_add_slang_spirv(kagami_ui_triangles_${_entry}
            SOURCES ui_triangles.slang
            ENTRY ${_entry}
            INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")
        list(APPEND _stage_targets kagami_ui_triangles_${_entry})
    endforeach()
endif()

# FSR 3.1 (docs/rendering.md §7.4): the SDK's headers behind the engine's resource access.
kagami_add_slang_spirv(kagami_fsr3
    SOURCES fsr3_upscale.slang fsr3_luma_pyramid.slang fsr3_shading_pyramid.slang
    INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}" "${KAGAMI_FIDELITYFX_SHADER_DIR}")

add_dependencies(kagami_shaders kagami_base_lighting kagami_fsr3 ${_stage_targets})
set(KAGAMI_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/spirv" CACHE INTERNAL "Compiled renderer shaders")
