// SPDX-License-Identifier: Apache-2.0
#pragma once

// Private state of kagami::renderer::Renderer, shared by its translation units.

#include "exposure.hpp"

#include <kagami/core/handle.hpp>
#include <kagami/render_graph/render_graph.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/shader_lib/passes.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::renderer {

/// A mesh: one device buffer holding vertices, indices and meshlet data, plus its BLAS.
struct MeshResource {
    rhi::BufferHandle buffer;
    rhi::AccelerationStructureHandle blas;
    gpu::MeshRecord record{};
    rhi::BlasTriangles triangles;
    std::uint32_t meshletCount = 0;
    std::uint32_t triangleCount = 0;
    Vec3 boundsCenter; ///< Object-space AABB center: the back-to-front key of translucents.
    std::string name;
    /// Object-space positions and triangle list, kept for emissive-triangle power (emitters.cpp).
    std::vector<Vec3> positions;
    std::vector<std::uint32_t> indices;
};

/// Light selection tables (emitters.cpp), cached across frames while the emitter set is stable.
struct EmitterTable {
    std::vector<gpu::AliasEntry> entries; ///< lights, then emissive triangles.
    std::vector<gpu::EmissiveTriangle> triangles;
    double power = 0.0; ///< Total power of the finite emitters.
    std::uint64_t key = 0;
    /// Incremented by every rebuild: light ids, and so ReSTIR DI reservoirs, do not survive one.
    std::uint64_t rebuilds = 0;
    bool valid = false;
    std::vector<std::byte> keyScratch;
    std::vector<float> weightScratch;
};

/// Physical-sky LUTs (atmosphere.cpp), created by the first atmosphere frame.
struct AtmosphereResources {
    rhi::TextureHandle transmittance;
    rhi::TextureHandle multiScattering;
    rhi::TextureHandle skyView;
    rhi::TextureHandle aerialScattering;    ///< 3D.
    rhi::TextureHandle aerialTransmittance; ///< 3D.
    rhi::BufferHandle importance;           ///< kSkyImportanceFloats.
    bool lutsWritten = false;               ///< Transmittance and multiple scattering.
    bool skyViewWritten = false;            ///< Sky view and importance map.
    bool aerialWritten = false;
    bool active = false;       ///< This frame uses the atmosphere.
    bool skyViewDirty = false; ///< This frame rewrites the sky view and importance map.
    struct Inputs {
        gpu::Float3 sunDirection{};
        gpu::Float3 sunIlluminance{};
        float viewRadius = 0.0F;
    };
    /// Inputs of the sky view on the GPU, valid with skyViewWritten. Only a submitted frame
    /// commits them (#96 A30): a frame that fails after prepareSky leaves the view dirty.
    Inputs written;
    Inputs frame; ///< This frame's: `written`, or the new inputs when skyViewDirty.
};

/// Froxel fog volumes (fog.cpp, docs/rendering.md §4.5), created by the first froxel-fog frame.
struct FogResources {
    explicit FogResources(FogGrid grid);

    platform::Extent extent; ///< Selected at renderer creation.
    /// 3D, ping-pong: albedo times the in-scattered radiance towards the camera (exposed; alpha:
    /// history frames); source[parity] is the newest.
    std::array<rhi::TextureHandle, 2> source;
    /// 3D, ping-pong with `source`: the luminance bands 0 and 1 of albedo times the NEE light.
    std::array<rhi::TextureHandle, 2> direction;
    /// 3D Rgba16Float, ping-pong with `source`: the luminance bands 0 and 1 of albedo times the
    /// indirect and multiply scattered light.
    std::array<rhi::TextureHandle, 2> indirect;
    rhi::TextureHandle scattering; ///< 3D: integrated in-scattering (exposed) and transmittance.
    std::array<bool, 2> sourceWritten{};
    bool scatteringWritten = false;
    std::uint32_t parity = 0;
    bool historyValid = false; ///< source[parity] holds the previous frame's fog.
    bool active = false;       ///< This frame runs fog_inject and fog_integrate.
};

struct ImageResource {
    rhi::TextureHandle texture;
    std::uint32_t sampled = 0;
};

/// Host data waiting for the next frame's upload pass.
struct PendingBuffer {
    rhi::BufferHandle staging;
    rhi::BufferHandle target;
    std::uint64_t size = 0;
};

struct PendingImage {
    rhi::BufferHandle staging;
    rhi::TextureHandle target;
    std::vector<std::uint64_t> mipOffsets;
};

/// Persistent texture with the graph state of its last use.
struct HistoryTexture {
    rhi::TextureHandle texture;
    bool written = false;
};

/// Persistent denoiser textures (docs/rendering.md §6.2), one set per ping-pong parity.
inline constexpr std::size_t kDnSlowDiffuse = 0; ///< Rgba16Float: rgb, history length.
inline constexpr std::size_t kDnSlowSpecular = 1;
/// Rgba16Float: diffuse (luminance, hit distance), specular (luminance, hit distance).
inline constexpr std::size_t kDnFast = 2;
inline constexpr std::size_t kDnStableDiffuse = 3; ///< Rgba16Float: stabilized rgb, hit distance.
inline constexpr std::size_t kDnStableSpecular = 4;
inline constexpr std::size_t kDnMoments = 5; ///< Rgba16Float: diffuse and specular (m1, m2).
inline constexpr std::size_t kDnGuide = 6;   ///< R32Uint: instance id.
inline constexpr std::size_t kDnDynamic = 7; ///< R8Unorm: dynamic-lighting age.
inline constexpr std::size_t kDenoiserTextureCount = 8;
// denoise.cpp binds each diffuse/specular pair by its diffuse slot: the specular one follows it
// (#96 A20).
static_assert(kDnSlowSpecular == kDnSlowDiffuse + 1 && kDnStableSpecular == kDnStableDiffuse + 1);

/// VisBuffer draw buckets (docs/rendering.md §8.1, §8.2): pipeline x cull mode. Bucket index is
/// masked * 2 + doubleSided; the frame issues one drawMeshTasks per non-empty bucket.
inline constexpr std::size_t kVisBuckets = 4;
[[nodiscard]] constexpr std::size_t visBucket(bool masked, bool doubleSided) noexcept {
    return (masked ? 2U : 0U) + (doubleSided ? 1U : 0U);
}

/// One instance of the translucent pass (docs/rendering.md §9): a drawMeshTasks over its own range
/// of FrameConstants::tasks, issued back to front.
struct TranslucentDraw {
    std::uint32_t instance = 0;
    std::uint32_t meshletCount = 0;
    std::uint32_t taskBase = 0;
    std::uint32_t taskCount = 0;
    bool doubleSided = false;
    bool blend = false;     ///< Alpha-blended: drawn forward; otherwise it refracts (prepass).
    float distance2 = 0.0F; ///< Squared camera distance of the bounds center.
};

struct HistoryBuffer {
    rhi::BufferHandle buffer;
    bool written = false;
};

/// Host-visible per-frame-slot buffers (Charter §6.1: one set per frame in flight).
struct FrameSlot {
    rhi::BufferHandle scene; ///< FrameConstants, records, task items, TLAS instances.
    std::uint64_t sceneCapacity = 0;
    rhi::AccelerationStructureHandle tlas;
    rhi::BufferHandle instanceStaging; ///< Host-written TLAS instances.
    rhi::BufferHandle instanceBuffer;  ///< Device copy built from (logical transfer queue).
    std::uint32_t tlasCapacity = 0;
    rhi::BufferHandle readback; ///< Radiance, display, motion, visibility, depth, pick.
    std::uint64_t readbackCapacity = 0;
};

/// Byte offsets inside FrameSlot::scene for the frame being declared.
struct SceneLayout {
    std::uint64_t instances = 0;
    std::uint64_t meshes = 0;
    std::uint64_t materials = 0;
    std::uint64_t materialExtensions = 0;
    std::uint64_t lights = 0;
    std::uint64_t tasks = 0;
    std::uint64_t emitters = 0;
    std::uint64_t emissiveTriangles = 0;
    std::uint64_t sky = 0;
    std::uint64_t particles = 0;
    std::uint64_t size = 0;
};

/// Byte offsets inside FrameSlot::readback.
struct ReadbackLayout {
    std::uint64_t radiance = 0;
    std::uint64_t display = 0;
    std::uint64_t motion = 0;
    std::uint64_t visibility = 0;
    std::uint64_t depth = 0;
    std::uint64_t pick = 0;
    std::uint64_t accumulated = 0;
    std::uint64_t size = 0;
};

struct LightingPipelines {
    rhi::PipelineHandle diCandidates;
    rhi::PipelineHandle diReuse;
    rhi::PipelineHandle cacheUpdate;
    rhi::PipelineHandle giTrace;
    rhi::PipelineHandle giReuse;
    rhi::PipelineHandle specTrace;
    /// GiRate::Checkerboard and Quarter (docs/rendering.md §5.2.1).
    rhi::PipelineHandle giTraceSparse;
    rhi::PipelineHandle giReuseSparse;
    rhi::PipelineHandle giUpsample;
};

struct Pipelines {
    rhi::PipelineHandle visbuffer;
    rhi::PipelineHandle visbufferMasked; ///< Alpha-cutout instances (docs/rendering.md §8.2).
    rhi::PipelineHandle translucent;     ///< Forward translucency (docs/rendering.md §9.1).
    /// Nearest refracting surface per pixel, shaded by translucentResolve (docs/rendering.md §9.2).
    rhi::PipelineHandle translucentPrepass;
    rhi::PipelineHandle translucentResolve;
    rhi::PipelineHandle translucentTemporal; ///< Translucent denoiser (docs/rendering.md §9.2).
    rhi::PipelineHandle translucentSpatial;
    rhi::PipelineHandle translucentGain;
    rhi::PipelineHandle translucentComposite;
    rhi::PipelineHandle particles; ///< Billboards of the translucent pass (docs/rendering.md §9.3).
    rhi::PipelineHandle resolve;
    rhi::PipelineHandle diPresample;
    LightingPipelines base;
    LightingPipelines extended;
    rhi::PipelineHandle cacheResolve;
    rhi::PipelineHandle cacheUpdateGlass;
    rhi::PipelineHandle giTraceGlass;
    rhi::PipelineHandle giTraceSparseGlass;
    rhi::PipelineHandle subsurface;
    rhi::PipelineHandle dnDynamic;
    rhi::PipelineHandle dnTemporal;
    rhi::PipelineHandle dnAtrous;
    rhi::PipelineHandle dnStabilize;
    rhi::PipelineHandle rrPack;
    rhi::PipelineHandle rrCompose;
    rhi::PipelineHandle accumulate;
    rhi::PipelineHandle spatial;
    rhi::PipelineHandle taau;
    rhi::PipelineHandle drt;
    rhi::PipelineHandle encode;
    rhi::PipelineHandle exposure;
    rhi::PipelineHandle pick;
    rhi::PipelineHandle bsdfLuts;
    rhi::PipelineHandle reference;
    rhi::PipelineHandle skyTransmittance;
    rhi::PipelineHandle skyMultiScattering;
    rhi::PipelineHandle skyView;
    rhi::PipelineHandle skyImportance;
    rhi::PipelineHandle aerialPerspective;
    rhi::PipelineHandle fogTiles;
    rhi::PipelineHandle fogInject;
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

    [[nodiscard]] std::array<rhi::PipelineHandle, 72> all() const {
        return {visbuffer,
                visbufferMasked,
                translucent,
                translucentPrepass,
                translucentResolve,
                translucentTemporal,
                translucentSpatial,
                translucentGain,
                translucentComposite,
                particles,
                resolve,
                subsurface,
                diPresample,
                base.diCandidates,
                base.diReuse,
                base.cacheUpdate,
                base.giTrace,
                base.giReuse,
                base.specTrace,
                base.giTraceSparse,
                base.giReuseSparse,
                base.giUpsample,
                extended.diCandidates,
                extended.diReuse,
                extended.cacheUpdate,
                extended.giTrace,
                extended.giReuse,
                extended.specTrace,
                extended.giTraceSparse,
                extended.giReuseSparse,
                extended.giUpsample,
                cacheResolve,
                cacheUpdateGlass,
                giTraceGlass,
                giTraceSparseGlass,
                dnDynamic,
                dnTemporal,
                dnAtrous,
                dnStabilize,
                rrPack,
                rrCompose,
                accumulate,
                spatial,
                drt,
                encode,
                exposure,
                pick,
                bsdfLuts,
                reference,
                skyTransmittance,
                skyMultiScattering,
                skyView,
                skyImportance,
                aerialPerspective,
                fogTiles,
                fogInject,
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
                taau};
    }
};

/// Graph ids of the frame being declared; pass callbacks capture `Impl*` and read them here.
struct FrameIds {
    rg::BufferId scene;
    rg::BufferId bsdfLuts;
    rg::BufferId instances; ///< TLAS instances on the device.
    rg::AccelerationStructureId tlas;
    rg::TextureId visibility;
    rg::TextureId depth;
    rg::TextureId motion;
    rg::TextureId reactive;
    std::array<rg::TextureId, 4> gbuffer; ///< position, normal, geometric, albedo
    /// diffuse, specular, diffuseAlbedo, specularAlbedo, emission (gpu::SignalSlots).
    std::array<rg::TextureId, 5> signals;
    rg::TextureId direct;          ///< Converge: the reference_pt sample.
    rg::BufferId denoiserReadback; ///< Readback::Denoiser planes (readback.cpp).
    std::array<rg::TextureId, kDenoiserTextureCount> denoiserIn;  ///< Previous frame.
    std::array<rg::TextureId, kDenoiserTextureCount> denoiserOut; ///< This frame.
    /// À-Trous ping-pong: [buffer][diffuse, specular]; dn_temporal writes buffer 0.
    std::array<std::array<rg::TextureId, 2>, 2> dnScratch;
    rg::TextureId historyIn;
    rg::TextureId historyOut;
    rg::BufferId diHistoryIn;   ///< gpu::DiHistory per pixel, previous frame.
    rg::BufferId diHistoryOut;  ///< gpu::DiHistory per pixel, this frame.
    rg::BufferId diTiles;       ///< gpu::DiTileSample[kDiTileCount * kDiTileSize], this frame.
    rg::BufferId diReservoirs;  ///< gpu::DiReservoir per pixel: initial plus temporal.
    rg::BufferId giHistoryIn;   ///< gpu::GiReservoir per pixel (per cell), previous frame.
    rg::BufferId giHistoryOut;  ///< gpu::GiReservoir per pixel (per cell), this frame.
    rg::BufferId giReservoirs;  ///< gpu::GiReservoir per pixel (per cell): initial plus temporal.
    rg::BufferId giMisses;      ///< gpu::GiMiss per cell (sparse GiRate only).
    rg::BufferId radianceCache; ///< gpu::CacheSlot[kCacheSlots].
    rg::BufferId cacheStaging;  ///< gpu::CacheStaging[kCacheSlots].
    rg::TextureId radiance;     ///< Internal scene radiance.
    /// What drt and the Radiance readback read: `radiance`, or taau's native output. Pass
    /// callbacks read ids at execution, so a pass never re-points an id at another resource.
    rg::TextureId output;
    rg::TextureId taauHistoryIn;
    rg::TextureId taauHistoryOut;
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
    } refraction;
    rg::TextureId hudless;
    rg::TextureId target;
    rg::BufferId readback;
    rg::BufferId tlasScratch;
    rg::BufferId blasScratch;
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
    rg::TextureId fogScattering;
};

/// Readback request of the most recent frame that asked for one.
struct ReadbackRequest {
    bool valid = false;
    std::uint32_t slot = 0;
    platform::Extent extent;
    rhi::DisplayEncoding encoding = rhi::DisplayEncoding::Sdr;
    Readback flags = Readback::None;
    ReadbackLayout layout;
    Vec3d origin;
    rhi::SyncPoint done;
};

struct Renderer::Impl {
    Impl(rhi::Device& d, FogGrid fogGrid) : device(&d), graph(&d), fog(fogGrid) {}

    rhi::Device* device;
    rg::RenderGraph graph;
    Pipelines pipelines;
    LightingPipelines lighting; ///< Selected for all mesh instances by gatherInstances().
    /// Set once the first frame has waited for every pipeline build.
    bool pipelinesReady = false;
    bool rrActive = false;
    bool rrRequested = false;
    /// Temporal frames since the last moving instance or denoiser reset (dn_dynamic, denoise.cpp).
    std::uint32_t framesSinceMoving = 0;
    rhi::SamplerHandle sampler;
    rhi::SamplerHandle clampSampler; ///< Linear, clamp to edge: sky LUTs and fog volumes.
    /// AcesParams of one display transform and output primaries (host-visible).
    struct AcesBuffer {
        float peakNits = 0.0F;
        color::RgbColorSpace limiting;
        bool hdr = false;
        rhi::BufferHandle buffer;
    };
    std::vector<AcesBuffer> aces;       ///< Created on first use by acesParams().
    detail::ExposureState autoExposure; ///< exposure.cpp
    /// BSDF compensation LUTs (docs/rendering.md §3.1), written by the first frame's bsdf_luts
    /// pass.
    rhi::BufferHandle bsdfLuts;
    /// World-space radiance cache (docs/rendering.md §5.1), created by the first frame.
    rhi::BufferHandle radianceCache;
    rhi::BufferHandle cacheStaging;
    bool bsdfLutsWritten = false;
    bool diHistoryValid = false;
    bool cacheWritten = false; ///< The radiance cache buffers hold zeroed or trained contents.
    bool clearCache = false;   ///< This frame empties the radiance cache.
    /// The last rendered frame changed the lighting (see historyLighting). A change after a steady
    /// frame (a light switched or moved once) also restarts the denoiser histories; an animated
    /// light, which changes every frame, keeps them, or its pixels would never accumulate.
    bool lightingChanged = false;
    Accumulation lastAccumulation = Accumulation::Temporal;

    HandlePool<MeshResource, MeshTag> meshes{4096};
    HandlePool<ImageResource, ImageTag> images{4096};
    /// A material's record and its parallel extension (same index in the uploaded arrays).
    struct MaterialGpu {
        gpu::MaterialRecord record;
        gpu::MaterialExtension extension;
        std::array<ImageId, 16> images; ///< Sampled images, so removeImage can refuse them.
    };
    HandlePool<MaterialGpu, MaterialTag> materials{4096};
    /// Live meshes in insertion order; uploaded mesh and material arrays use Handle::index().
    std::vector<MeshId> meshOrder;
    std::uint32_t materialCount = 0;

    std::vector<PendingBuffer> pendingBuffers;
    std::vector<PendingImage> pendingImages;
    /// meshOrder[builtBlas..] are the meshes whose BLAS no submitted frame has built: addMesh
    /// appends to meshOrder and a submitted frame builds them all (#96 A09).
    std::size_t builtBlas = 0;

    // Reusable per-frame staging buffers for writeScene() (no per-frame heap churn).
    std::vector<gpu::InstanceRecord> scratchInstances;
    /// One task list per VisBuffer bucket, concatenated into the scene buffer in that order.
    std::array<std::vector<gpu::TaskItem>, kVisBuckets> scratchBucketTasks;
    std::vector<gpu::TaskItem> scratchTasks;
    std::vector<rhi::AccelerationStructureInstance> scratchTlasInstances;
    std::vector<gpu::MeshRecord> scratchMeshes;
    std::vector<gpu::MaterialRecord> scratchMaterials;
    std::vector<gpu::MaterialExtension> scratchMaterialExtensions;
    std::vector<gpu::LightRecord> scratchLights;
    /// Particles of a real-time frame, back to front (docs/rendering.md §9.3).
    std::vector<gpu::ParticleRecord> scratchParticles;
    std::vector<gpu::DecalRecord> scratchDecals;
    /// This frame's graph ids of every BLAS, in meshOrder (declareUploads).
    std::vector<rg::AccelerationStructureId> scratchBlas;
    EmitterTable emitterTable;
    AtmosphereResources atmosphere;
    FogResources fog;
    std::uint32_t jitterIndex = 0; ///< Halton phase of this frame (TAAU).

    std::array<FrameSlot, rhi::kFramesInFlight> slots{};
    std::array<HistoryBuffer, 2> diHistory{}; ///< gpu::DiHistory per pixel, ping-pong.
    std::array<HistoryBuffer, 2> giHistory{}; ///< gpu::GiReservoir per pixel, ping-pong.
    /// diHistory[historyParity] holds the previous frame's reservoirs when diHistoryValid and
    /// emitterTable.rebuilds == diHistoryRebuilds (a Converge frame or a resize invalidates it).
    std::uint64_t diHistoryRebuilds = 0;
    /// lightingKey() of the frame the reservoir and cache histories were written for, and of the
    /// frame being rendered. A lighting change drops the reservoirs and clears the cache, whose
    /// stored radiance would otherwise outlive the light that produced it. Sky samples in the
    /// reservoirs must not survive a switch away from the atmosphere, whose LUTs then go away.
    std::uint64_t historyLighting = 0;
    std::uint64_t frameLighting = 0;
    platform::Extent historyExtent;
    std::array<HistoryTexture, 2> history{}; ///< Rgba32Float ping-pong.
    std::uint32_t historyParity = 0;
    /// Created by the first Temporal frame; denoiserValid when the previous frame wrote them.
    std::array<std::array<HistoryTexture, kDenoiserTextureCount>, 2> denoiser{};
    platform::Extent rrExtent{};
    platform::Extent denoiserExtent;
    bool denoiserValid = false;
    /// TAAU (taau.cpp): native ping-pong histories, created by the first upscaled frame;
    /// taauValid when the previous frame wrote taauHistory[historyParity].
    bool taauValid = false;
    bool upscaled = false; ///< This frame runs TAAU.
    std::array<HistoryTexture, 2> taauHistory{};
    platform::Extent taauExtent;
    /// Translucent denoiser (translucent.cpp, §9.2): ping-pong history (Rgba32Float: rgb, history
    /// length), refracting instance per pixel (R32Uint) and refraction anchor per pixel
    /// (Rgba32Float, TranslucentResolveParams::anchor), created by the first frame with a
    /// refracting instance; translucentValid when the previous frame wrote the [historyParity] set.
    std::array<HistoryTexture, 2> translucentHistory{};
    std::array<HistoryTexture, 2> translucentInstances{};
    std::array<HistoryTexture, 2> translucentAnchors{};
    platform::Extent translucentExtent;
    /// Per instance (float), for translucentGainCapacity instances; valid with translucentValid.
    HistoryBuffer translucentGain;
    std::uint32_t translucentGainCapacity = 0;
    bool translucentValid = false;
    bool refracting = false;      ///< This frame has refracting instances (translucent_prepass).
    float taauMaxHistory = 16.0F; ///< max(16, phaseCount).
    gpu::Float2 jitter{};         ///< Internal pixels (gpu::FrameConstants::jitter).
    /// The previous frame's jitter and internal extent (commitHistories).
    gpu::Float2 prevJitter{};
    platform::Extent prevInternalExtent;
    /// Dynamic resolution (taau.cpp, §7.3): the controller's scale and the operating point it
    /// serves (nominal scale, budget, native extent), its integral term (log-scale units) and the
    /// lighting timings of its open window. nominal == 0 when the previous frame did not run it.
    struct DynamicResolution {
        static constexpr std::uint32_t kSamples = 8;
        float scale = 1.0F;
        float nominal = 0.0F;
        float budget = 0.0F;
        std::uint32_t samples = 0;
        platform::Extent native;
        double integral = 0.0;
        double sumMs = 0.0;
        /// Device frames whose timings are in the window (#96 A28).
        std::array<std::uint64_t, kSamples> sampleFrames{};
        /// Internal extent of each recent frame rendered at this operating point, by device
        /// frame; `frame` is the device frame + 1 (0: none). Timings arrive kFramesInFlight + 1
        /// frames late and count only when their frame's tag matches the current extent.
        struct Tag {
            std::uint64_t frame = 0;
            platform::Extent extent;
        };
        std::array<Tag, rhi::kFramesInFlight + 2> rendered{};
    } dynamicResolution;

    FrameIds ids;
    SceneLayout scene;
    std::uint32_t taskCount = 0;
    /// First FrameConstants::tasks entry of each VisBuffer bucket; bucket b spans
    /// [taskOffsets[b], taskOffsets[b + 1]).
    std::array<std::uint32_t, kVisBuckets + 1> taskOffsets{};
    /// Translucent instances of a real-time frame, back to front, after the VisBuffer buckets.
    std::vector<TranslucentDraw> translucentDraws;
    bool transmissiveInstances = false; ///< Sets gpu::kFrameTransmissive.
    bool movingInstances = false;       ///< Some instance carries gpu::kInstanceMoving.
    /// FrameDesc::subsurface and some instance's material has gpu::kMaterialSubsurface (§14).
    bool subsurfacePass = false;
    /// GI sampling rate of this frame and of the frame that wrote the GI history (§5.2.1).
    GiRate giRate = GiRate::Full;
    GiRate historyGiRate = GiRate::Full;
    /// The particles draw after the first `particleOrder` translucentDraws: their centroid sorts
    /// among the instances like one more instance.
    std::size_t particleOrder = 0;
    std::uint32_t instanceCount = 0;
    std::uint32_t lastTriangles = 0;
    std::uint64_t frameAddress = 0;
    platform::Extent frameExtent; ///< Internal extent.
    /// Allocated extent of the internal targets and histories: the nominal scale's, so a dynamic
    /// scale change never reallocates (§2.1). Equals frameExtent without dynamic resolution.
    platform::Extent allocExtent;
    std::array<std::uint32_t, 2> groups{}; ///< 8x8 compute workgroups covering frameExtent.
    platform::Extent nativeExtent;         ///< Target extent; frameExtent without upscaling.
    std::array<std::uint32_t, 2> nativeGroups{};
    ReadbackRequest readback;
    Readback frameReadbacks = Readback::None; ///< The declared frame's FrameTarget::readbacks.
    rhi::BufferHandle denoiserReadback;       ///< Shared by the frame slots (Readback::Denoiser).
    std::uint64_t denoiserReadbackCapacity = 0;

    // Per-frame push constants, written while declaring and read by pass callbacks.
    gpu::AccumulateParams accumulateMode{};
    std::uint32_t diTemporal = 0;
    /// The GI history and the DI history's surfaces hold the previous frame (no emitter-table
    /// condition: GI samples are positions, not light ids).
    std::uint32_t giTemporal = 0;
    /// Rotating receiver phase of this frame and of the frame that wrote the GI history
    /// (§5.2.1); it advances every frame. The rates are giRate and historyGiRate.
    std::uint32_t giPhase = 0;
    std::uint32_t prevGiPhase = 0;
    std::uint32_t view = gpu::kViewLit;
    gpu::EncodeParams encode{};
    gpu::DofParams dof{};               ///< Slots filled per pass.
    gpu::MotionBlurParams motionBlur{}; ///< Slots filled per pass.
    std::array<std::uint32_t, 2> pickPixel{};

    ~Impl();
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    /// Queues every pipeline build on the device's job system and returns without waiting.
    [[nodiscard]] Result<void> createPipelines(std::string_view shaderDirectory);
    /// Waits once for the builds queued by createPipelines(); later calls return immediately.
    [[nodiscard]] Result<void> waitPipelines();
    [[nodiscard]] Result<bool> pollPipelines();
    [[nodiscard]] Result<MeshId> addMesh(const MeshData& data);
    [[nodiscard]] Result<ImageId> addImage(const ImageData& image);

    /// Writes the slot's scene buffer (growing it) and fills `scene`, taskCount, frameAddress.
    [[nodiscard]] Result<void> growTlas(FrameSlot& slot, std::uint32_t capacity) const;
    [[nodiscard]] Result<void> writeScene(const FrameDesc& frame, platform::Extent extent,
                                          std::uint32_t slot);
    /// Fills scratchInstances, scratchTasks (bucket by bucket, with taskOffsets) and
    /// scratchTlasInstances from the frame's instances, and counts lastTriangles.
    [[nodiscard]] Result<void> gatherInstances(const FrameDesc& frame, const Vec3d& origin);
    /// translucent.cpp: fills scratchParticles and particleOrder, after gatherInstances.
    [[nodiscard]] Result<void> gatherParticles(const FrameDesc& frame, const Vec3d& origin);
    [[nodiscard]] Result<void> gatherDecals(const FrameDesc& frame, const Vec3d& origin);
    /// Fills InstanceRecord::emitter, refreshes emitterTable and the selection constants.
    /// `lights` must hold the directional lights first.
    void buildEmitters(std::span<gpu::InstanceRecord> instanceRecords,
                       std::span<const InstanceDesc> instanceDescs,
                       std::span<const gpu::LightRecord> lights, bool sky,
                       gpu::FrameConstants& constants);
    void rebuildEmitterTable(std::span<const gpu::InstanceRecord> instanceRecords,
                             std::span<const InstanceDesc> instanceDescs,
                             std::span<const gpu::LightRecord> lights, std::uint32_t triangleCount);
    // Physical sky (atmosphere.cpp).
    [[nodiscard]] Result<void> ensureAtmosphere();
    void destroyAtmosphere() const;
    [[nodiscard]] static double atmosphereViewRadius(const CameraDesc& camera);
    /// Multiplies the sun's color by its Rec.709 transmittance from `viewRadius` (km).
    static void attenuateSun(gpu::LightRecord& sun, double viewRadius);
    /// Activates the atmosphere for this frame when `enabled` and returns its SkyRecord for
    /// `sun` (unattenuated), creating the LUTs on first use and flagging a stale sky view.
    [[nodiscard]] Result<gpu::SkyRecord>
    prepareSky(bool enabled, const std::optional<gpu::LightRecord>& sun, double viewRadius);
    void declareSky();
    /// Declares the sky reads of a pass that evaluates the environment or aerial perspective.
    void readSky(rg::PassBuilder& pass, rg::ShaderStages stages = rg::ShaderStages::Compute) const;
    /// Declares the reads of a pass that shades G-buffer pixels: scene, BSDF LUTs, TLAS,
    /// G-buffer and sky.
    void readShading(rg::PassBuilder& pass) const;
    void finishSky();
    // Froxel fog (fog.cpp).
    /// Activates the froxel fog for this frame when `enabled`, creating its volumes on first use,
    /// and fills its FrameConstants fields and flag; `reset` drops the history.
    [[nodiscard]] Result<void> prepareFog(bool enabled, bool reset, gpu::FrameConstants& constants);
    void destroyFog() const;
    /// Imports the fog volumes into the graph, before the radiance cache reads the history.
    void importFog();
    /// fog_inject and fog_integrate; `reset` drops the history.
    void declareFog();
    /// Declares the fog reads of a pass that calls applyFroxelFog.
    void readFog(rg::PassBuilder& pass) const;
    void finishFog();
    /// After a frame executes: the new source becomes the history.
    void commitFog();
    /// Declares the upload and BLAS passes for pending resources and imports every BLAS.
    /// Returns the BLAS versions the TLAS build reads.
    [[nodiscard]] std::span<const rg::AccelerationStructureId> declareUploads();
    /// Reservoir histories (recreated on resize), plus the denoiser's textures for a Temporal frame
    /// (`withDenoiser`) or the accumulation history otherwise.
    [[nodiscard]] Result<void> ensureHistory(platform::Extent extent, bool withDenoiser);
    [[nodiscard]] Result<void> createReservoirHistory(platform::Extent extent);
    [[nodiscard]] Result<void> ensureRadianceCache();
    [[nodiscard]] Result<void> renderFrame(const FrameDesc& frame, const FrameTarget& target);
    [[nodiscard]] Result<FrameReadback> takeReadback();

    [[nodiscard]] gpu::GBufferSlots gbufferSlots(const rg::PassContext& context) const;
    [[nodiscard]] gpu::SignalSlots signalSlots(const rg::PassContext& context) const;
    /// A lighting pass adds to the diffuse and specular signals, dividing by the stored albedos,
    /// and may mark the emission w (markDynamic).
    void addToSignals(rg::PassBuilder& pass);

private:
    // Frame declaration steps (frame.cpp), in pass order.
    [[nodiscard]] rg::TextureId createTarget(rhi::Format format, rhi::TextureUsage usage,
                                             std::string_view name);
    [[nodiscard]] rg::TextureId createNativeTarget(rhi::Format format, rhi::TextureUsage usage,
                                                   std::string_view name);
    void declareTlas(std::span<const rg::AccelerationStructureId> blas, const FrameSlot& slot);
    void declareGeometry(bool readbackDepth);
    /// Temporal and Mean: ReSTIR DI and indirect passes. Converge: the reference path tracer.
    void declareLighting(bool reference);
    /// ReSTIR DI (restir_di.cpp): adds direct lighting to `ids.signals`.
    void declareDirectLighting();
    /// Radiance cache, ReSTIR GI and specular rays (restir_gi.cpp): add to `ids.signals`.
    void declareIndirectLighting();
    void declareGiFull();   ///< gi_trace and gi_reuse per pixel (GiRate::Full).
    void declareGiSparse(); ///< gi_trace, gi_reuse and gi_upsample (§5.2.1).
    /// Mean and Converge: 1/N history and the Mirror-0 spatial pass, writing `ids.radiance`.
    void declareAccumulation(const FrameDesc& frame);
    /// Temporal (denoise.cpp): the engine denoiser and remodulate, writing `ids.radiance`.
    [[nodiscard]] Result<void> ensureDenoiser(platform::Extent extent);
    [[nodiscard]] Result<void> ensureTranslucentHistory(platform::Extent extent);
    void declareDenoiser(bool reset);
    [[nodiscard]] Result<void> prepareFrameHistories(const FrameDesc& frame);
    void declareRayReconstruction(const CameraDesc& camera, bool reset);
    /// TAAU (taau.cpp): picks this frame's extents and jitter, before writeScene().
    void updateJitter(const FrameDesc& frame, Readback readbacks, std::uint32_t phases);
    [[nodiscard]] Result<void> beginUpscaling(const FrameDesc& frame,
                                              const FrameTarget& frameTarget);
    /// Dynamic resolution: this frame's scale from the lighting time of frame N−2.
    [[nodiscard]] float controlScale(const Taau& taau);
    /// Sets `ids.output`: `ids.radiance`, or in an upscaled frame its TAAU upscale.
    void declareTaau(bool reset);
    /// Thin-lens depth of field (post.cpp, §11) on `ids.output`; fNumber 0 declares nothing.
    void declareDof(const CameraDesc& camera);
    /// Camera motion blur (post.cpp, §11) on `ids.output`; shutterAngle 0 declares nothing.
    void declareMotionBlur(const CameraDesc& camera);
    /// Bloom and flare (post.cpp, §11): blend into `ids.output`; an intensity of 0 skips the
    /// effect.
    void declarePost(const FrameDesc& frame);
    void declareGlare(rg::TextureId source, gpu::UInt2 extent, std::uint32_t lines,
                      float intensity);
    /// Temporal and Mean (translucent.cpp): forward translucency over `ids.radiance`. Converge
    /// frames have no translucent draws: the reference traces those instances itself.
    void declareTranslucent(bool reset);
    void declareRefraction(rg::TextureId& translucent, bool reset);
    void declareBlending(rg::TextureId& translucent);
    /// Chooses the frame's EV100 (Manual, or the adapted auto-exposure) before writeScene().
    void updateExposure(const FrameDesc& frame, std::uint32_t slotIndex);
    /// Auto-exposure histogram of the final radiance, read back by updateExposure().
    void declareExposure(const FrameDesc& frame, std::uint32_t slotIndex);
    /// Device address of the AcesParams of `transform` on an SDR or HDR encoding.
    [[nodiscard]] Result<std::uint64_t> acesParams(const DisplayTransform& transform, bool hdr);
    struct OutputSetup {
        DisplayTransform transform;
        std::uint64_t acesAddress = 0;
    };
    /// Validates the target, sizes the denoiser readback and resolves the display transform
    /// and AcesParams.
    [[nodiscard]] Result<OutputSetup> prepareOutput(const FrameDesc& frame,
                                                    const FrameTarget& target);
    void declareOutput(const FrameDesc& frame, const FrameTarget& target,
                       const OutputSetup& output);
    /// After a frame executes: marks what it wrote and flips the history parity.
    void commitHistories(Accumulation accumulation);
    [[nodiscard]] Result<ReadbackLayout> declareReadbacks(const FrameTarget& target,
                                                          FrameSlot& slot);
    /// Checks that the frame can serve its Accumulated and Denoiser readbacks; sizes the shared
    /// denoiser buffer for `extent`.
    [[nodiscard]] Result<void> prepareReadbacks(const FrameDesc& frame, platform::Extent extent);
    /// Readback::Denoiser: copies the denoiser's inputs; called right after dn_temporal.
    void declareDenoiserReadback();
    /// Readback::Denoiser: copies dnScratch[filtered] after the last À-Trous iteration.
    void declareFilteredReadback(std::size_t filtered);
};

/// Bindless storage slot of a graph texture.
/// Hash of everything about `lights` and `environment` that affects lighting, in world space.
[[nodiscard]] std::uint64_t lightingKey(std::span<const LightDesc> lights,
                                        const EnvironmentDesc& environment);

[[nodiscard]] inline std::uint32_t storageSlot(const rg::PassContext& context, rg::TextureId id) {
    return context.device().storageIndex(context.texture(id));
}

} // namespace kagami::renderer
