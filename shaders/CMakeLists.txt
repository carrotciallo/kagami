# SPDX-License-Identifier: Apache-2.0
# Renderer pass modules (Charter §7.5): compiled offline with the pinned Slang compiler into
# ${CMAKE_CURRENT_BINARY_DIR}/spirv, which callers pass to kagami::renderer::RendererDesc.

set(_overlay)
if(KAGAMI_DEBUG_OVERLAY)
    set(_overlay ui_triangles.slang)
endif()

# Only the six BSDF-heavy passes get a second material class (docs/rendering.md §3.1).
set(_lighting di_candidates.slang di_reuse.slang cache.slang gi_trace.slang gi_upsample.slang spec_trace.slang)
kagami_add_slang_spirv(kagami_base_lighting
    SOURCES ${_lighting}
    LINK common/base.slang
    INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")

kagami_add_slang_spirv(kagami_shaders
    SOURCES
        visbuffer.slang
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
        particles.slang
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
        ui_quads.slang
        vendor_upscale.slang
        ${_overlay}
    INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")

# Single-entry task and mesh modules for the mesh-shading pipelines (#148).
set(_stage_targets)
foreach(_entry IN ITEMS taskMain meshMain meshMaskedMain meshTranslucentMain)
    kagami_add_slang_spirv(kagami_visbuffer_${_entry}
        SOURCES visbuffer.slang
        ENTRY ${_entry}
        INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")
    list(APPEND _stage_targets kagami_visbuffer_${_entry})
endforeach()

# FSR 3.1 (docs/rendering.md §7.4): the SDK's headers behind the engine's resource access.
kagami_add_slang_spirv(kagami_fsr3
    SOURCES fsr3_upscale.slang fsr3_luma_pyramid.slang fsr3_shading_pyramid.slang
    INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}" "${KAGAMI_FIDELITYFX_SHADER_DIR}")

add_dependencies(kagami_shaders kagami_base_lighting kagami_fsr3 ${_stage_targets})
set(KAGAMI_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/spirv" CACHE INTERNAL "Compiled renderer shaders")
