# SPDX-License-Identifier: Apache-2.0
# Renderer pass modules (Charter §7.5): compiled offline with the pinned Slang compiler into
# ${CMAKE_CURRENT_BINARY_DIR}/spirv, which callers pass to kagami::renderer::RendererDesc.

kagami_add_slang_spirv(kagami_shaders
    SOURCES
        visbuffer.slang
        resolve.slang
        di_candidates.slang
        di_presample.slang
        di_reuse.slang
        cache.slang
        gi_trace.slang
        gi_reuse.slang
        spec_trace.slang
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
        pick.slang
        bsdf_luts.slang
        reference_pt.slang
        sky.slang
    INCLUDE_DIRS "${CMAKE_CURRENT_SOURCE_DIR}")

set(KAGAMI_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/spirv" CACHE INTERNAL "Compiled renderer shaders")
