// SPDX-License-Identifier: Apache-2.0
#pragma once

// Pipelines of kagami::renderer::Renderer::Impl (renderer_impl.hpp).

#include <kagami/rhi/device.hpp>

#include <array>

namespace kagami::renderer {

struct LightingPipelines {
    rhi::PipelineHandle diCandidates;
    rhi::PipelineHandle diReuse;
    rhi::PipelineHandle networkDirect; ///< In place of both where a network denoises.
    rhi::PipelineHandle networkDirectSmooth;
    rhi::PipelineHandle cacheUpdate;
    rhi::PipelineHandle giTrace;
    /// Frames with transmissive instances: gi_trace_glass over the pixels gi_trace queued.
    rhi::PipelineHandle giTraceGlass;
    rhi::PipelineHandle giTraceSparseGlass; ///< The same over queued sparse cells.
    rhi::PipelineHandle specTrace;
    /// GiRate::Checkerboard and Quarter (docs/rendering.md §5.2.1).
    rhi::PipelineHandle giTraceSparse;
    rhi::PipelineHandle giUpsample;
};

/// FSR 3.1 (docs/rendering.md §7.4).
struct Fsr3Pipelines {
    rhi::PipelineHandle clear;
    rhi::PipelineHandle inputs;
    rhi::PipelineHandle lumaPyramid;
    rhi::PipelineHandle shadingPyramid;
    rhi::PipelineHandle shading;
    rhi::PipelineHandle reactivity;
    rhi::PipelineHandle instability;
    rhi::PipelineHandle accumulate;
};

struct Pipelines {
    rhi::PipelineHandle visbuffer;
    rhi::PipelineHandle visbufferMasked; ///< Alpha-cutout instances (docs/rendering.md §8.2).
    rhi::PipelineHandle skin;            ///< GPU skinning (docs/animation.md §4.1).
    rhi::PipelineHandle instanceCull;    ///< Task list and indirect counts (docs/geometry.md §4.1).
    rhi::PipelineHandle meshletCull;     ///< Meshlet lists of the draws.
    rhi::PipelineHandle hizTiles;        ///< Hi-Z levels 0 to 5 (docs/geometry.md §4.2).
    rhi::PipelineHandle hizTop;          ///< Hi-Z levels 6 and up.
    rhi::PipelineHandle translucent;     ///< Forward translucency (docs/rendering.md §9.1).
    /// Nearest refracting surface per pixel, shaded by translucentResolve (docs/rendering.md §9.2).
    rhi::PipelineHandle translucentPrepass;
    rhi::PipelineHandle translucentResolve;
    /// The same for a network that denoises: what is behind the glass, and its reflections.
    rhi::PipelineHandle networkGlass, networkReflection;
    rhi::PipelineHandle translucentTemporal; ///< Translucent denoiser (docs/rendering.md §9.2).
    rhi::PipelineHandle translucentSpatial;
    rhi::PipelineHandle translucentGain;
    rhi::PipelineHandle networkGuides;
    rhi::PipelineHandle translucentComposite;
    rhi::PipelineHandle glassImage; ///< Joins the parts of networkGlass and networkReflection.
    rhi::PipelineHandle particles; ///< Billboards of the translucent pass (docs/rendering.md §9.3).
    rhi::PipelineHandle resolve;
    rhi::PipelineHandle diPresample;
    LightingPipelines base;
    LightingPipelines extended;
    rhi::PipelineHandle cacheResolve;
    rhi::PipelineHandle cacheUpdateGlass;
    rhi::PipelineHandle giTraceGlass;
    rhi::PipelineHandle giTraceSparseGlass;
    rhi::PipelineHandle networkGi; ///< One ray per block, for a network that denoises.
    rhi::PipelineHandle subsurface;
    rhi::PipelineHandle toonVisibility; ///< Key light of toon surfaces (docs/rendering.md §4.6).
    rhi::PipelineHandle toonTemporal;
    rhi::PipelineHandle toonShade;
    rhi::PipelineHandle dnDynamic;
    rhi::PipelineHandle dnSpread;
    rhi::PipelineHandle dnGuide;
    rhi::PipelineHandle dnTemporal;
    rhi::PipelineHandle dnAtrous;
    rhi::PipelineHandle dnAtrousWide;
    rhi::PipelineHandle dnCompose;
    rhi::PipelineHandle dnComposeSparse;
    rhi::PipelineHandle lightingInputs;
    rhi::PipelineHandle glassGather;
    rhi::PipelineHandle specularGather;
    rhi::PipelineHandle translucentUpsample;
    rhi::PipelineHandle accumulate;
    rhi::PipelineHandle spatial;
    rhi::PipelineHandle taau;
    Fsr3Pipelines fsr3;
    rhi::PipelineHandle vendorInputs;
    rhi::PipelineHandle vendorOutput;
    rhi::PipelineHandle drt;
    rhi::PipelineHandle encode;
    rhi::PipelineHandle compose; ///< The UI over a presented frame (frame_generation.cpp).
    rhi::PipelineHandle exposure;
    rhi::PipelineHandle acousticsDirect; ///< docs/audio.md §7.
    rhi::PipelineHandle acousticsPaths;
    rhi::PipelineHandle pick;
    rhi::PipelineHandle bsdfLuts;
    rhi::PipelineHandle reference;
    rhi::PipelineHandle skyTransmittance;
    rhi::PipelineHandle skyMultiScattering;
    rhi::PipelineHandle skyView;
    rhi::PipelineHandle skyImportance;
    rhi::PipelineHandle aerialPerspective;
    rhi::PipelineHandle shaftMap;
    rhi::PipelineHandle fogTiles;
    rhi::PipelineHandle fogInject;
    rhi::PipelineHandle fogCells;
    rhi::PipelineHandle fogIntegrate;
    rhi::PipelineHandle bloomDown;
    rhi::PipelineHandle bloomUp;
    rhi::PipelineHandle bloomComposite;
    rhi::PipelineHandle flare;
    rhi::PipelineHandle glareStreak;
    rhi::PipelineHandle glareComposite;
    rhi::PipelineHandle dofPrepare;
    rhi::PipelineHandle dofTiles;
    rhi::PipelineHandle dofGather;
    rhi::PipelineHandle dofComposite;
    rhi::PipelineHandle motionPrepare;
    rhi::PipelineHandle motionTiles;
    rhi::PipelineHandle motionBlur;
    rhi::PipelineHandle motionResolve;
#if !defined(KAGAMI_SHIPPING) || !KAGAMI_SHIPPING
    rhi::PipelineHandle solid;
    rhi::PipelineHandle pickVisBuffer;
#endif
    rhi::PipelineHandle probe;
    rhi::PipelineHandle tsncDecode;
    rhi::PipelineHandle tsncMipDownsample;

#if !defined(KAGAMI_SHIPPING) || !KAGAMI_SHIPPING
    static constexpr std::size_t kPipelineCount = 111;
#else
    static constexpr std::size_t kPipelineCount = 109;
#endif

    [[nodiscard]] std::array<rhi::PipelineHandle, kPipelineCount> all() const {
        // 4 slots are LightingPipelines::giTrace{,Sparse}Glass on base/extended (used only on
        // Impl::lighting, aliased from pipelines.giTrace{,Sparse}Glass).
        static_assert(sizeof(Pipelines) == sizeof(rhi::PipelineHandle) * (kPipelineCount + 4),
                      "update Pipelines::all() when adding or removing a pipeline");
        return {visbuffer,
                visbufferMasked,
                skin,
                instanceCull,
                meshletCull,
                hizTiles,
                hizTop,
                translucent,
                translucentPrepass,
                translucentResolve,
                networkGlass,
                networkReflection,
                translucentTemporal,
                translucentSpatial,
                translucentGain,
                networkGuides,
                translucentComposite,
                glassImage,
                particles,
                resolve,
                subsurface,
                toonVisibility,
                toonTemporal,
                toonShade,
                diPresample,
                base.diCandidates,
                base.diReuse,
                base.networkDirect,
                base.networkDirectSmooth,
                base.cacheUpdate,
                base.giTrace,
                base.specTrace,
                base.giTraceSparse,
                base.giUpsample,
                extended.diCandidates,
                extended.diReuse,
                extended.networkDirect,
                extended.networkDirectSmooth,
                extended.cacheUpdate,
                extended.giTrace,
                extended.specTrace,
                extended.giTraceSparse,
                extended.giUpsample,
                cacheResolve,
                cacheUpdateGlass,
                giTraceGlass,
                giTraceSparseGlass,
                networkGi,
                dnDynamic,
                dnSpread,
                dnGuide,
                dnTemporal,
                dnAtrous,
                dnAtrousWide,
                dnCompose,
                dnComposeSparse,
                lightingInputs,
                glassGather,
                specularGather,
                translucentUpsample,
                accumulate,
                spatial,
                drt,
                encode,
                compose,
                exposure,
                acousticsDirect,
                acousticsPaths,
                pick,
                bsdfLuts,
                reference,
                skyTransmittance,
                skyMultiScattering,
                skyView,
                skyImportance,
                aerialPerspective,
                shaftMap,
                fogTiles,
                fogInject,
                fogCells,
                fogIntegrate,
                bloomDown,
                bloomUp,
                bloomComposite,
                flare,
                glareStreak,
                glareComposite,
                dofPrepare,
                dofTiles,
                dofGather,
                dofComposite,
                motionPrepare,
                motionTiles,
                motionBlur,
                motionResolve,
                taau,
                fsr3.clear,
                fsr3.inputs,
                fsr3.lumaPyramid,
                fsr3.shadingPyramid,
                fsr3.shading,
                fsr3.reactivity,
                fsr3.instability,
                fsr3.accumulate,
                vendorInputs,
                vendorOutput,
#if !defined(KAGAMI_SHIPPING) || !KAGAMI_SHIPPING
                solid,
                pickVisBuffer,
#endif
                probe,
                tsncDecode,
                tsncMipDownsample};
    }
};

} // namespace kagami::renderer
