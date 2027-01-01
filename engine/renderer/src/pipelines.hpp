// SPDX-License-Identifier: Apache-2.0
#pragma once

// Pipelines of kagami::renderer::Renderer::Impl (renderer_impl.hpp).

#include <kagami/rhi/device.hpp>

#include <array>

namespace kagami::renderer {

struct LightingPipelines {
    rhi::PipelineHandle directLight;
    rhi::PipelineHandle directLightSmooth;
    rhi::PipelineHandle cacheUpdate;
    rhi::PipelineHandle giTrace;
    rhi::PipelineHandle specTrace;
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
    /// Nearest refracting surface per pixel (docs/rendering.md §9.2), which the next three shade:
    /// what is behind it, its reflections, and both of them for FrameDesc::ultraTransmission.
    rhi::PipelineHandle translucentPrepass;
    rhi::PipelineHandle glassRefraction, glassReflection, translucentUltra;
    /// Most rays of these passes, and what those end on; the full kernels follow the few others
    /// (shaders/common/ray_queue.slang).
    rhi::PipelineHandle glassQuick, giQuick, specQuick, glassShade, giShade, specShade;
    rhi::PipelineHandle glassFill;   ///< The pixels that followed no path of glassQuick.
    rhi::PipelineHandle glassImage;  ///< Joins the parts of the glass.
    rhi::PipelineHandle translucentComposite;
    rhi::PipelineHandle networkGuides;
    rhi::PipelineHandle particles; ///< Billboards of the translucent pass (docs/rendering.md §9.3).
    rhi::PipelineHandle resolve;
    rhi::PipelineHandle diPresample;
    LightingPipelines base;
    LightingPipelines extended;
    rhi::PipelineHandle cacheResolve;
    rhi::PipelineHandle cacheUpdateGlass;
    rhi::PipelineHandle subsurface;
    rhi::PipelineHandle toonVisibility; ///< Key light of toon surfaces (docs/rendering.md §4.6).
    rhi::PipelineHandle toonTemporal;
    rhi::PipelineHandle toonShade;
    rhi::PipelineHandle lightCompose;
    rhi::PipelineHandle accumulate;
    rhi::PipelineHandle taau;
    rhi::PipelineHandle networkInputs;
    rhi::PipelineHandle networkOutput;
    rhi::PipelineHandle networkSteady;
    rhi::PipelineHandle lightWay;
    rhi::PipelineHandle resolveMirrors;
    rhi::PipelineHandle nativeMirrors;
    rhi::PipelineHandle nativeEdges;
    rhi::PipelineHandle nativeSurface; ///< NativeSurfaces frames (native.cpp).
    rhi::PipelineHandle nativeCompose;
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
    static constexpr std::size_t kPipelineCount = 91;
#else
    static constexpr std::size_t kPipelineCount = 89;
#endif

    [[nodiscard]] std::array<rhi::PipelineHandle, kPipelineCount> all() const {
        static_assert(sizeof(Pipelines) == sizeof(rhi::PipelineHandle) * kPipelineCount,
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
                glassRefraction,
                glassReflection,
                glassQuick,
                giQuick,
                specQuick,
                glassShade,
                giShade,
                specShade,
                translucentUltra,
                glassFill,
                glassImage,
                translucentComposite,
                networkGuides,
                particles,
                resolve,
                subsurface,
                toonVisibility,
                toonTemporal,
                toonShade,
                diPresample,
                base.directLight,
                base.directLightSmooth,
                base.cacheUpdate,
                base.giTrace,
                base.specTrace,
                extended.directLight,
                extended.directLightSmooth,
                extended.cacheUpdate,
                extended.giTrace,
                extended.specTrace,
                cacheResolve,
                cacheUpdateGlass,
                lightCompose,
                accumulate,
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
                networkInputs,
                networkOutput,
                networkSteady,
                resolveMirrors,
                nativeMirrors,
                nativeEdges,
                nativeSurface,
                nativeCompose,
                lightWay,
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
