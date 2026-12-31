// SPDX-License-Identifier: Apache-2.0
#pragma once

// What one declared frame hands to its pass callbacks and to its readback.

#include "renderer_resources.hpp"

#include <kagami/render_graph/render_graph.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>

#include <array>
#include <cstdint>

namespace kagami::renderer {

/// Graph ids of the frame being declared; pass callbacks capture `Impl*` and read them here.
struct FrameIds {
    /// The samples a lighting grid took at each pixel of the frame: those of the previous frame,
    /// and with this one's.
    struct PixelSamples {
        rg::TextureId in;
        rg::TextureId out;
    };
    rg::BufferId scene;
    rg::BufferId drawSlots;       ///< FrameSlot::drawSlots (cull.cpp).
    rg::BufferId tasks;           ///< FrameSlot::tasks (cull.cpp).
    rg::BufferId meshSlots;       ///< DrawSlot[] of the mesh draws, filled by meshlet_cull.
    rg::BufferId meshlets;        ///< The length of each draw's list, then the lists (cull.cpp).
    rg::BufferId visibilityWords; ///< OcclusionState::visibility (occlusion.cpp).
    rg::BufferId hiz;             ///< Hi-Z pyramid of the phase-1 depth.
    rg::BufferId drawnMeshlets;   ///< Counter meshlet_cull adds to.
    /// Finest mip per sampled slot that resolve and translucent ask for (streaming.cpp); invalid
    /// while no streamed image exists.
    rg::BufferId textureFeedback;
    rg::BufferId bsdfLuts;
    rg::BufferId instances; ///< TLAS instances on the device.
    rg::AccelerationStructureId tlas;
    rg::AccelerationStructureId tlasTransmissive;
    rg::TextureId visibility;
    rg::TextureId depth;
    rg::TextureId motion;
    rg::TextureId imageMotion;
    rg::TextureId reactive;
    std::array<rg::TextureId, 5> gbuffer; ///< position, normal, geometric, albedo, lodOffset
    /// diffuse, specular, diffuseAlbedo, specularAlbedo, emission, direct (gpu::SignalSlots).
    std::array<rg::TextureId, 7> signals;
    rg::BufferId marks;            ///< SignalSlots::marks.
    rg::TextureId direct;          ///< Converge: the reference_pt sample.
    rg::BufferId denoiserReadback; ///< Readback::Denoiser planes (readback.cpp).
    std::array<rg::TextureId, kDenoiserTextureCount> denoiserIn;  ///< Previous frame.
    std::array<rg::TextureId, kDenoiserTextureCount> denoiserOut; ///< This frame.
    /// À-Trous ping-pong: [buffer][diffuse, specular]; dn_temporal writes buffer 0.
    std::array<std::array<rg::TextureId, 4>, 2> dnScratch;
    rg::TextureId historyIn;
    rg::TextureId historyOut;
    rg::BufferId diHistoryIn;  ///< gpu::DiHistory per pixel, previous frame.
    rg::BufferId diHistoryOut; ///< gpu::DiHistory per pixel, this frame.
    /// Key light of toon surfaces (toon.cpp).
    struct Toon {
        rg::TextureId sample;
        rg::TextureId historyIn;
        rg::TextureId historyOut;
        rg::TextureId filtered;
    } toon;
    rg::BufferId diTiles;       ///< gpu::DiTileSample[kDiTileCount * kDiTileSize], this frame.
    rg::BufferId diReservoirs;  ///< gpu::DiReservoir per pixel: initial plus temporal.
    rg::BufferId giSamples;     ///< gpu::GiSample per cell (sparse GiRate only).
    rg::BufferId blockLights;   ///< gpu::BlockLight per block, where a network denoises.
    rg::BufferId giGlassArgs;   ///< gi_trace_glass dispatch (GiTraceParams::glassArgs).
    rg::BufferId giGlassQueue;  ///< Pixels for gi_trace_glass (GiTraceParams::glassQueue).
    rg::BufferId radianceCache; ///< gpu::CacheSlot[kCacheSlots].
    rg::BufferId shafts;        ///< gpu::ShaftTexel, the shaft maps of the frame.
    rg::BufferId cacheStaging;  ///< gpu::CacheStaging[kCacheSlots].
    rg::TextureId radiance;     ///< Internal scene radiance.
    /// What drt and the Radiance readback read: `radiance`, or taau's native output. Pass
    /// callbacks read ids at execution, so a pass never re-points an id at another resource.
    rg::TextureId output;
    rg::TextureId taauHistoryIn;
    rg::TextureId taauHistoryOut;
    rg::TextureId vendorDepth;  ///< What vendors' libraries read (vendor_upscale.cpp).
    rg::TextureId vendorMotion; ///< Like vendorDepth.
    /// What the network reads (Impl::neural): normal and roughness, diffuse and specular albedo.
    std::array<rg::TextureId, 3> guides;
    rg::TextureId tint; ///< The albedo that its input lacks.
    /// FSR 3.1 (fsr3.cpp); slots of gpu::Fsr3Params.
    struct Fsr3 {
        std::array<rg::TextureId, kFsr3TextureCount> previous;
        std::array<rg::TextureId, kFsr3TextureCount> next;
        rg::BufferId reconstructedDepth;
        rg::TextureId dilatedMotion;
        rg::TextureId dilatedDepth;
        rg::TextureId farthestDepth;
        rg::TextureId farthestDepthHalf;
        std::array<rg::TextureId, 3> shadingPyramid;
        rg::TextureId shadingChange;
        rg::TextureId dilatedReactive;
        rg::TextureId lumaInstability;
        rg::TextureId newLocks;
    } fsr3;
    /// Depth of field (post.cpp): half-resolution source, tiles, far and near fields, native CoC.
    std::array<rg::TextureId, 5> dof;
    /// Motion blur (post.cpp): blurred result, native blur vectors, tiles.
    std::array<rg::TextureId, 3> motionBlur;
    /// Refracting translucent layer and its denoiser (translucent.cpp, §9.2).
    struct Refraction {
        rg::TextureId visibility;
        rg::TextureId guide;
        rg::TextureId layer;
        rg::TextureId reflection; ///< Unfiltered, added back by the last spatial step.
        rg::TextureId scratch;
        rg::TextureId historyIn;
        rg::TextureId historyOut;
        rg::TextureId instancesIn;
        rg::TextureId instancesOut;
        rg::TextureId anchorsIn;  ///< Previous frame's refraction anchors.
        rg::TextureId anchorsOut; ///< This frame's, from the resolve.
        rg::BufferId energy;      ///< Per instance: kept and clamped-off luminance (uint2).
        rg::BufferId gain;        ///< Per instance: the firefly energy gain (float).
        // With a lighting grid the glass has its own motion and reactive mask there, and the
        // prepass writes those of the whole frame.
        rg::TextureId motion;
        rg::TextureId reactive;
        rg::TextureId frameVisibility;
        rg::TextureId frameMotion;
        rg::TextureId through; ///< What the glass lets pass of the opaque image.
        rg::TextureId throughIn;
        rg::TextureId throughOut;
        rg::TextureId place;  ///< Where in that image.
        PixelSamples samples; ///< Renderer::Impl::glassSamples.
    } refraction;
    PixelSamples specularSamples; ///< Renderer::Impl's.
    struct {
        rg::TextureId sum;
        float intensity = 0.0F;
    } bloom;                 ///< For drt to add; intensity 0 without.
    rg::TextureId reference; ///< Held reference radiance for split view (output.cpp).
    rg::TextureId hudless;
    rg::TextureId ui; ///< UIColorAndAlpha; invalid without an overlay.
    rg::TextureId target;
    rg::BufferId readback;
    rg::BufferId exposureHistogram; ///< This frame exports a histogram to the host.
    rg::BufferId acousticSamples;   ///< This frame exports acoustics samples to the host.
    rg::BufferId tlasScratch;
    rg::BufferId blasScratch;
    rg::BufferId posedScratch;
    rg::BufferId palettes; ///< PosedVertices of the slot (skinning.cpp).
    rg::BufferId posedVertices;
    rg::BufferId posedPositions;
    // Atmosphere frames only.
    rg::TextureId skyTransmittance;
    rg::TextureId skyMultiScattering;
    rg::TextureId skyView;
    rg::TextureId aerialScattering;
    rg::TextureId aerialTransmittance;
    rg::BufferId skyImportance;
    // Froxel-fog frames only.
    rg::TextureId fogHistory; ///< The previous frame's source.
    rg::TextureId fogSource;
    rg::TextureId fogHistoryDirection; ///< The previous frame's NEE bands.
    rg::TextureId fogSourceDirection;
    rg::TextureId fogHistoryIndirect; ///< The previous frame's indirect band 0.
    rg::TextureId fogSourceIndirect;
    rg::TextureId fogSourceSoft;
    rg::TextureId fogHistorySoft;
    rg::TextureId fogScattering;
};

/// Readback request of the most recent frame that asked for one.
struct ReadbackRequest {
    bool valid = false;
    std::uint32_t slot = 0;
    platform::Extent extent; ///< Of the viewport.
    platform::Extent displayExtent;
    rhi::DisplayEncoding encoding = rhi::DisplayEncoding::Sdr;
    Readback flags = Readback::None;
    bool hasProbe = false;
    ReadbackLayout layout;
    Vec3d origin;
    rhi::SyncPoint done;
    rhi::SyncPoint denoiserDone;
};

} // namespace kagami::renderer
