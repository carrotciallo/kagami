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
struct RayQueue { ///< Renderer::Impl::createRayQueue().
    rg::BufferId buffer;
    std::uint32_t rays = 0; ///< At most.
};

struct FrameIds {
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
    rg::TextureId reactive;
    /// NativeSurfaces frames (native.cpp): what the culls test and draw, at the native extent.
    struct Native {
        rg::TextureId visibility;
        rg::TextureId depth;
        rg::TextureId glass; ///< As refraction.visibility.
        rg::TextureId normal;
        rg::TextureId tint;
        rg::TextureId motion;
        rg::TextureId color;
        rg::TextureId distanceBefore; ///< gpu::NativeParams::depth of the previous frame.
        rg::TextureId distance;
    } native;
    /// position, normal, geometric, albedo, lodOffset, mirror
    std::array<rg::TextureId, 6> gbuffer;
    struct Signals { ///< gpu::SignalSlots.
        rg::TextureId specular;
        rg::TextureId diffuseAlbedo;
        rg::TextureId specularAlbedo;
        rg::TextureId emission;
        rg::TextureId direct;
    } signals;
    rg::TextureId historyIn;
    rg::TextureId historyOut;
    /// Key light of toon surfaces (toon.cpp).
    struct Toon {
        rg::TextureId sample;
        rg::TextureId historyIn;
        rg::TextureId historyOut;
        rg::TextureId filtered;
        rg::BufferId surfacesIn; ///< gpu::ToonSurface per pixel.
        rg::BufferId surfacesOut;
    } toon;
    rg::BufferId diTiles;       ///< gpu::DiTileSample[kDiTileCount * kDiTileSize], this frame.
    rg::BufferId blockLights;   ///< gpu::BlockLight per block.
    struct RayQueues {
        RayQueue gi;
        RayQueue spec;
        RayQueue glass;
    } rayQueues;
    rg::BufferId radianceCache; ///< gpu::CacheSlot[kCacheSlots].
    rg::BufferId shafts;        ///< gpu::ShaftTexel, the shaft maps of the frame.
    rg::BufferId cacheStaging;  ///< gpu::CacheStaging[kCacheSlots].
    rg::TextureId radiance;     ///< Internal scene radiance.
    /// What drt and the Radiance readback read: `radiance`, or its native reconstruction. Pass
    /// callbacks read ids at execution, so a pass never re-points an id at another resource.
    rg::TextureId output;
    rg::TextureId taauHistoryIn;
    rg::TextureId taauHistoryOut;
    rg::TextureId networkDepth;  ///< What vendors' libraries read (network.cpp).
    rg::TextureId networkMotion; ///< Like networkDepth.
    /// What Open Image Denoise reads: normal and roughness, diffuse and specular albedo.
    std::array<rg::TextureId, 3> guides;
    rg::TextureId mirrorImage; ///< gpu::SpecTraceParams::image; invalid without.
    rg::TextureId lightWays;   ///< gpu::LightWayParams::wayOut.
    rg::TextureId tint;        ///< The albedo that its input lacks.
    rg::TextureId blended;     ///< What blends over the surfaces; invalid without.
    /// Depth of field (post.cpp): half-resolution source, tiles, far and near fields, native CoC.
    std::array<rg::TextureId, 5> dof;
    /// Motion blur (post.cpp): blurred result, native blur vectors, tiles.
    std::array<rg::TextureId, 3> motionBlur;
    /// The nearest refracting surface of each pixel (translucent.cpp, §9.2).
    struct Refraction {
        rg::TextureId visibility;
        rg::TextureId motion;
        rg::TextureId guide; ///< Normal and roughness.
        rg::TextureId layer; ///< Its own light.
        rg::TextureId reflection;
        rg::TextureId through;  ///< What it lets pass of the opaque image.
        rg::TextureId place;    ///< Where in that image.
        rg::TextureId mirrored; ///< The lamps that panes mirror, part of `layer`.
    } refraction;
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
};

} // namespace kagami::renderer
