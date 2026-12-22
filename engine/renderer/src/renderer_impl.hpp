// SPDX-License-Identifier: Apache-2.0
#pragma once

// Private state of kagami::renderer::Renderer, shared by its translation units.

#include "exposure.hpp"
#include "renderer_resources.hpp"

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
#include <utility>
#include <vector>

namespace kagami::renderer {

struct LightingPipelines {
    rhi::PipelineHandle diCandidates;
    rhi::PipelineHandle diReuse;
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

struct Pipelines {
    rhi::PipelineHandle visbuffer;
    rhi::PipelineHandle visbufferMasked; ///< Alpha-cutout instances (docs/rendering.md §8.2).
    rhi::PipelineHandle instanceCull;    ///< Task list and indirect counts (docs/geometry.md §4.1).
    rhi::PipelineHandle hizTiles;        ///< Hi-Z levels 0 to 5 (docs/geometry.md §4.2).
    rhi::PipelineHandle hizTop;          ///< Hi-Z levels 6 and up.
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
    rhi::PipelineHandle dnAtrousWide;
    rhi::PipelineHandle dnCompose;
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
                instanceCull,
                hizTiles,
                hizTop,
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
                base.specTrace,
                base.giTraceSparse,
                base.giUpsample,
                extended.diCandidates,
                extended.diReuse,
                extended.cacheUpdate,
                extended.giTrace,
                extended.specTrace,
                extended.giTraceSparse,
                extended.giUpsample,
                cacheResolve,
                cacheUpdateGlass,
                giTraceGlass,
                giTraceSparseGlass,
                dnDynamic,
                dnTemporal,
                dnAtrous,
                dnAtrousWide,
                dnCompose,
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
    rg::BufferId drawSlots;       ///< FrameSlot::drawSlots (cull.cpp).
    rg::BufferId tasks;           ///< FrameSlot::tasks (cull.cpp).
    rg::BufferId visibilityWords; ///< OcclusionState::visibility (occlusion.cpp).
    rg::BufferId hiz;             ///< Hi-Z pyramid of the phase-1 depth.
    rg::BufferId drawnMeshlets;   ///< Counter the VisBuffer task shader adds to.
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
    std::array<rg::TextureId, 5> gbuffer; ///< position, normal, geometric, albedo, lodOffset
    /// diffuse, specular, diffuseAlbedo, specularAlbedo, emission, direct (gpu::SignalSlots).
    std::array<rg::TextureId, 6> signals;
    rg::TextureId direct;          ///< Converge: the reference_pt sample.
    rg::BufferId denoiserReadback; ///< Readback::Denoiser planes (readback.cpp).
    std::array<rg::TextureId, kDenoiserTextureCount> denoiserIn;  ///< Previous frame.
    std::array<rg::TextureId, kDenoiserTextureCount> denoiserOut; ///< This frame.
    /// À-Trous ping-pong: [buffer][diffuse, specular]; dn_temporal writes buffer 0.
    std::array<std::array<rg::TextureId, 3>, 2> dnScratch;
    rg::TextureId historyIn;
    rg::TextureId historyOut;
    rg::BufferId diHistoryIn;   ///< gpu::DiHistory per pixel, previous frame.
    rg::BufferId diHistoryOut;  ///< gpu::DiHistory per pixel, this frame.
    rg::BufferId diTiles;       ///< gpu::DiTileSample[kDiTileCount * kDiTileSize], this frame.
    rg::BufferId diReservoirs;  ///< gpu::DiReservoir per pixel: initial plus temporal.
    rg::BufferId giSamples;     ///< gpu::GiSample per cell (sparse GiRate only).
    rg::BufferId giGlassArgs;   ///< gi_trace_glass dispatch (GiTraceParams::glassArgs).
    rg::BufferId giGlassQueue;  ///< Pixels for gi_trace_glass (GiTraceParams::glassQueue).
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
    rg::TextureId ui; ///< UIColorAndAlpha; invalid without an overlay.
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
    /// The previous frame's dn_dynamic age is bound and not known to be 0 everywhere.
    bool dynamicAgeValid = false;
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
    /// The radiance cache restarts at the next frame that uses it: this one, or the first after
    /// Converge frames.
    bool clearCache = false;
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
        MaterialDesc desc; ///< Rebuilds the record when a streamed image moves to a new slot.
    };
    HandlePool<MaterialGpu, MaterialTag> materials{4096};
    /// Live meshes in insertion order; uploaded mesh and material arrays use Handle::index().
    std::vector<MeshId> meshOrder;
    std::uint32_t materialCount = 0;

    std::vector<PendingBuffer> pendingBuffers;
    std::vector<PendingImage> pendingImages;
    ResidencyState streaming;
    /// One BLAS LOD of a mesh.
    struct BlasRef {
        MeshId mesh;
        std::uint32_t lod = 0;
        friend bool operator==(const BlasRef&, const BlasRef&) = default;
    };
    /// BlasState::Pending structures in creation order: addMesh queues LOD0 and the TLAS
    /// residency queues coarser LODs on first use. A submitted frame builds them all (#96 A09).
    std::vector<BlasRef> pendingBlas;
    /// Shared by the builds of every frame (uploads.cpp). Reused rather than replaced per frame:
    /// retired buffers would come and go in the budget that the residency fits BLAS into.
    struct BlasScratch {
        rhi::BufferHandle buffer;
        std::uint64_t bytes = 0;
        std::uint64_t need = 0; ///< The most any BLAS LOD added so far builds with.
        bool used = false;      ///< A submitted frame built with it.
    } blasScratch;
    /// docs/geometry.md §5.2: built structures whose compacted size the GPU has not reported yet.
    std::vector<BlasRef> compactQueue;
    /// This frame's compactions (beginCompaction): the mesh already holds the compacted BLAS,
    /// which compact_blas fills from `source`; `source` is destroyed once the frame executed.
    struct Compaction {
        BlasRef blas;
        rhi::AccelerationStructureHandle source;
    };
    std::vector<Compaction> compactions;
    std::vector<RtTier> rtTiers; ///< Of frame.instances[i].
    /// compact_blas copies: (source, compacted) graph ids, in compactions order.
    std::vector<std::pair<rg::AccelerationStructureId, rg::AccelerationStructureId>>
        scratchCompactCopies;

    // Reusable per-frame staging buffers for writeScene() (no per-frame heap churn).
    std::vector<gpu::InstanceRecord> scratchInstances;
    /// Cull items per VisBuffer bucket, their slot the bucket-local chunk; concatenated into
    /// scratchCullItems in bucket order (with the chunk's slot and taskBase), followed by the
    /// translucent draws.
    std::array<std::vector<gpu::CullItem>, kVisBuckets> scratchBucketItems;
    /// Worst-case task items per chunk of each bucket, each at most rhi::kMaxMeshTaskGroupsX.
    std::array<std::vector<std::uint32_t>, kVisBuckets> scratchBucketChunks;
    std::vector<gpu::CullItem> scratchCullItems;
    std::vector<gpu::DrawSlot> scratchDrawSlots;
    std::vector<rhi::AccelerationStructureInstance> scratchTlasInstances;
    std::vector<rhi::AccelerationStructureInstance> scratchTransmissiveTlasInstances;
    std::vector<gpu::MeshRecord> scratchMeshes;
    std::vector<gpu::MaterialRecord> scratchMaterials;
    std::vector<gpu::MaterialExtension> scratchMaterialExtensions;
    std::vector<gpu::LightRecord> scratchLights;
    std::vector<ResidencyState::FitItem> scratchFitItems;    ///< updateStreaming
    std::vector<ResidencyState::FitItem> scratchFitRequests; ///< updateStreaming
    std::vector<ResidencyState::PageItem> scratchPageItems;  ///< updateMeshStreaming
    std::vector<ResidencyState::BlasItem> scratchBlasItems;  ///< updateBlasResidency
    std::vector<std::uint8_t> scratchStaleImages;            ///< updateStreaming
    /// Particles of a real-time frame, back to front (docs/rendering.md §9.3).
    std::vector<gpu::ParticleRecord> scratchParticles;
    std::vector<gpu::DecalRecord> scratchDecals;
    /// This frame's graph ids of every created BLAS (BlasLevel::graphIndex; declareUploads).
    std::vector<rg::AccelerationStructureId> scratchBlas;
    EmitterTable emitterTable;
    AtmosphereResources atmosphere;
    FogResources fog;
    std::uint32_t jitterIndex = 0; ///< Halton phase of this frame (TAAU).

    std::array<FrameSlot, rhi::kFramesInFlight> slots{};
    std::array<HistoryBuffer, 2> diHistory{}; ///< gpu::DiHistory per pixel, ping-pong.
    /// diHistory[historyParity] holds the previous frame's reservoirs when diHistoryValid and
    /// emitterTable.key == diHistoryEmitters (a Converge frame or a resize invalidates it).
    std::uint64_t diHistoryEmitters = 0;
    /// lightingKey() of the frame the reservoir and cache histories were written for, and of the
    /// frame being rendered. A lighting change drops the reservoirs and clears the cache, whose
    /// stored radiance would otherwise outlive the light that produced it. Sky samples in the
    /// reservoirs must not survive a switch away from the atmosphere, whose LUTs then go away.
    std::uint64_t historyLighting = 0;
    std::uint64_t frameLighting = 0;
    /// lightKey() of every light of the same two frames: which ones LightRecord::changed marks.
    std::vector<std::uint64_t> historyLightKeys;
    std::vector<std::uint64_t> frameLightKeys;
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
    /// frame timings of its open window. nominal == 0 when the previous frame did not run it.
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
    /// VisBuffer draws in bucket order, DrawSlot i for visDraws[i]; instance_cull fills each
    /// from its taskBase.
    std::vector<VisDraw> visDraws;
    std::uint32_t cullItemCount = 0;
    /// The VisBuffer draws' cull items, first in scratchCullItems; phase 2 tests only these.
    std::uint32_t visCullItems = 0;
    std::uint32_t drawSlotCount = 0; ///< visDraws plus one per translucent draw.
    std::uint32_t taskCapacity = 0;  ///< TaskItems the frame's cull items can append.
    float lodScale = 0.0F;           ///< VisBufferParams::lodScale of the VisBuffer draws.
    /// Phase 2's draw slots follow the drawSlotCount phase-1 ones, its task items the
    /// taskCapacity phase-1 ones.
    OcclusionState occlusion;
    /// Translucent instances of a real-time frame, back to front, after the VisBuffer buckets.
    std::vector<TranslucentDraw> translucentDraws;
    /// The last ones in scratchTlasInstances, which tlasTransmissive also holds; nonzero sets
    /// gpu::kFrameTransmissive.
    std::uint32_t transmissiveInstances = 0;
    /// Some instance carries gpu::kInstanceMoving, or the lights or environment changed.
    bool dynamicLighting = false;
    bool menuShown = false; ///< Menu-only frames followed the last 3D frame.
    /// FrameDesc::subsurface and some instance's material has gpu::kMaterialSubsurface (§14).
    bool subsurfacePass = false;
    /// GI sampling rate of this frame (§5.2.1).
    GiRate giRate = GiRate::Full;
    /// The particles draw after the first `particleOrder` translucentDraws: their centroid sorts
    /// among the instances like one more instance.
    std::size_t particleOrder = 0;
    std::uint32_t instanceCount = 0;
    std::uint32_t tlasInstanceCount = 0; ///< Instances in the TLAS (docs/geometry.md §5.1).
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
    /// Rotating receiver phase of the sparse GI rates (§5.2.1); it advances every frame.
    std::uint32_t giPhase = 0;
    /// FrameConstants::exposure of what the last gi_trace left in cacheStaging; 0: nothing.
    float cacheStagedExposure = 0.0F;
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

    /// Writes the slot's scene buffer (growing it and the cull buffer) and fills `scene`,
    /// frameAddress.
    [[nodiscard]] Result<void> growTlas(FrameSlot& slot, std::uint32_t capacity) const;
    /// Recreates `buffer` when `capacity` is below desc.size, at least doubling it.
    [[nodiscard]] Result<void> reserveBuffer(rhi::BufferHandle& buffer, std::uint64_t& capacity,
                                             rhi::BufferDesc desc) const;
    /// Points `constants` at the slot's emitter table copy, rewriting it after a rebuild.
    [[nodiscard]] Result<void> writeEmitters(FrameSlot& slot, gpu::FrameConstants& constants);
    [[nodiscard]] Result<void> uploadEmitterMeshes();
    [[nodiscard]] Result<void> writeScene(const FrameDesc& frame, platform::Extent extent,
                                          std::uint32_t slot);
    /// Fills scratchInstances, scratchCullItems (bucket by bucket, with visDraws) and
    /// scratchTlasInstances from the frame's instances, and counts lastTriangles.
    [[nodiscard]] Result<void> gatherInstances(const FrameDesc& frame, const Vec3d& origin);
    /// Appends the bucket chunks' and translucent draws' cull items to scratchCullItems with
    /// their slots and task bases; sets visDraws, drawSlotCount and taskCapacity.
    void layoutCullItems();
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
                             std::span<const gpu::LightRecord> lights);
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
    /// A Staging buffer for an upload. When the budget is exhausted, flushes the queued uploads
    /// and retries once.
    [[nodiscard]] Result<rhi::BufferHandle> createStaging(std::uint64_t size,
                                                          std::string_view name);
    /// Executes an upload-only graph in a frame of its own and waits for it: queued copies
    /// complete and their staging is released. Mesh BLAS builds stay queued for the next frame.
    [[nodiscard]] Result<void> flushUploads();
    /// Swaps each queued mesh whose compacted size is known to a compacted BLAS, before
    /// writeScene() addresses the BLAS in TLAS instances.
    void beginCompaction();
    /// After a submitted frame: pending BLAS become Built and queue for compaction; compaction
    /// sources are destroyed.
    void commitBlas();
    /// Releases a queued upload's staging and the buffer or image a resize replaces.
    void releasePendingBuffer(const PendingBuffer& pending);
    void releasePendingImage(const PendingImage& pending);
    /// Releases every queued upload: after the frame that ran them, or unused with the renderer.
    void releaseUploads();
    /// streaming.cpp (docs/geometry.md §6.3): reads the slot's texture feedback, fits the wanted
    /// levels of streamed images into the Textures budget, resizes images whose levels arrived
    /// or must go, and refreshes the residency requests. Runs before writeScene().
    void updateStreaming(const FrameDesc& frame, std::uint32_t slotIndex);
    /// mesh_streaming.cpp (docs/geometry.md §6.2): the same for fine pages and the Geometry
    /// budget, from the needs traceLod() noted last frame. Appends its requests.
    void updateMeshStreaming(bool converge);
    /// Moves a streamed mesh to a buffer with or without the fine page (mesh_streaming.cpp).
    void resizeMesh(MeshId id, MeshResource& mesh, MeshPaging& page, bool fine);
    /// The feedback buffer's clear, before resolve.
    void declareTextureFeedback();
    /// Its copy to the frame slot's host buffer, after the last pass that writes it.
    [[nodiscard]] Result<void> declareTextureFeedbackReadback(std::uint32_t slotIndex);
    [[nodiscard]] Result<std::span<std::byte>> stagingFor(const ResidencyRequest& request);
    void commitResidency(const ResidencyRequest& request, bool filled);
    /// Replaces a streamed image's texture with one whose mip 0 is full-chain level `top`
    /// (streaming.cpp): kept levels are copied, staged ones uploaded.
    void resizeImage(ImageId id, ImageResource& image, std::uint32_t top);
    /// resolve and translucent_resolve: the feedback buffer's address (0 when off), and its
    /// declaration on their pass.
    [[nodiscard]] std::uint64_t textureFeedbackAddress(const rg::PassContext& context) const;
    void writeTextureFeedback(rg::PassBuilder& pass);
    /// Registers a new sampled slot of `image` for feedback.
    void ownSlot(ImageId image, const ImageResource& resource);
    /// residency.cpp (docs/geometry.md §5.1). `lodScale` is pixels per meter at 1 m over τ_rt;
    /// 0 keeps every instance at LOD0 in the TLAS. `budget` counts down the BLAS LOD triangles
    /// this frame may still create.
    struct RtView {
        float lodScale = 0.0F;
        float rasterScale = 0.0F; ///< The same over FrameDesc::lodPixels; 0 draws level 0.
        float nearPlane = 0.0F;
        float dropAngle = 0.0F;
        std::uint64_t budget = 0;
    };
    [[nodiscard]] RtView rtView(const FrameDesc& frame) const;
    /// Fits the BLAS LODs into the AccelerationStructures budget, from the needs traceLod() noted
    /// last frame, and destroys those outside the fit. Runs before writeScene().
    void updateBlasResidency();
    /// Destroys a BLAS LOD that no pending build or compaction uses.
    void dropBlas(MeshId id, MeshResource& mesh, std::uint32_t lod);
    /// The BLAS LOD frame.instances[index] traces this frame, or nullopt when it leaves the
    /// TLAS. Creates and queues a missing LOD's BLAS on first use, within `rt.budget`. Notes
    /// whether the instance needs the mesh's fine page; `level0`: the raster draws level 0.
    [[nodiscard]] std::optional<std::uint32_t> traceLod(std::size_t index, const InstanceDesc& desc,
                                                        MeshResource& mesh, bool pinned,
                                                        bool level0, RtView& rt,
                                                        const Vec3d& origin);
    /// Notes that an instance of angular size `angle` in the TLAS wants BLAS LOD `lod`, and
    /// provides it or a coarser one.
    void wantBlas(MeshId id, MeshResource& mesh, std::uint32_t lod, float angle, RtView& rt);
    /// Whether BLAS LOD `lod` of `mesh` exists, creating it within `rt.budget` when the
    /// AccelerationStructures budget holds it.
    [[nodiscard]] bool provideBlas(MeshId id, MeshResource& mesh, std::uint32_t lod, RtView& rt);
    /// Creates BLAS LOD `lod` of `mesh` (BlasState::Pending); the caller queues it.
    [[nodiscard]] Result<void> createBlas(MeshResource& mesh, std::uint32_t lod) const;
    /// Declares the upload and BLAS passes for pending resources and imports every BLAS.
    /// Returns the BLAS versions the TLAS build reads.
    [[nodiscard]] Result<std::span<const rg::AccelerationStructureId>> declareUploads();
    /// Reservoir histories (recreated on resize), plus the denoiser's textures for a Temporal frame
    /// (`withDenoiser`) or the accumulation history otherwise.
    [[nodiscard]] Result<void> ensureHistory(platform::Extent extent, bool withDenoiser);
    [[nodiscard]] Result<void> createReservoirHistory(platform::Extent extent);
    [[nodiscard]] Result<void> ensureRadianceCache();
    [[nodiscard]] Result<void> renderFrame(const FrameDesc& frame, const FrameTarget& target);
    /// FrameTarget::scene3d == false.
    [[nodiscard]] Result<void> renderMenu(const FrameTarget& target);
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
    /// instance_cull (cull.cpp): resets the draw slots and appends the visible task items.
    void declareInstanceCull(const FrameSlot& slot);
    /// The indirect mesh draw of DrawSlot `slot` (cull.cpp); the pass declares readCull.
    void drawCullSlot(rg::PassContext& c, std::uint32_t slot) const;
    void readCull(rg::PassBuilder& pass) const;
    /// The VisBuffer pass of one cull phase (frame.cpp); `phase` is a gpu::kCull* value.
    void declareVisBuffer(std::string_view name, std::uint32_t phase);
    [[nodiscard]] gpu::OcclusionParams occlusionParams(rg::PassContext& c,
                                                       std::uint32_t phase) const;
    // Two-phase occlusion culling (occlusion.cpp, docs/geometry.md §4.2).
    /// End of gatherInstances: sets lodScale, the VisBuffer cull items' visibility words and
    /// occlusion.active, and grows the visibility buffer.
    [[nodiscard]] Result<void> prepareCulling(const FrameDesc& frame);
    /// Reads the drawn-meshlet count `slot` recorded kFramesInFlight frames ago, creating its
    /// host-visible buffer on first use.
    [[nodiscard]] Result<void> beginCullStats(FrameSlot& slot);
    /// Imports or clears the visibility words (with the phase-1 cull).
    void declareVisibility();
    /// Hi-Z build, phase-2 instance_cull and the phase-2 VisBuffer draws.
    void declareOcclusionPhase2();
    /// Copies the drawn-meshlet counter into the slot's host-visible buffer.
    void declareCullStats(FrameSlot& slot);
    void declareGeometry(bool readbackDepth);
    /// Temporal and Mean: ReSTIR DI and indirect passes. Converge: the reference path tracer.
    void declareLighting(bool reference);
    /// ReSTIR DI (restir_di.cpp): adds direct lighting to `ids.signals`.
    void declareDirectLighting();
    /// Radiance cache, GI and specular rays (indirect.cpp): add to `ids.signals`.
    void declareIndirectLighting();
    [[nodiscard]] bool giDeposits() const;
    void declareGiFull();                          ///< gi_trace per pixel (GiRate::Full).
    void declareGiSparse();                        ///< gi_trace per cell and gi_upsample (§5.2.1).
    void declareGlassQueue(std::uint64_t entries); ///< gi_trace_glass queue of pixels or cells.
    /// Mean and Converge: 1/N history and the Mirror-0 spatial pass, writing `ids.radiance`.
    void declareAccumulation(const FrameDesc& frame);
    /// Temporal (denoise.cpp): the engine denoiser and remodulate, writing `ids.radiance`.
    [[nodiscard]] Result<void> ensureDenoiser(platform::Extent extent);
    [[nodiscard]] Result<void> ensureTranslucentHistory(platform::Extent extent);
    void importDenoiser();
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
    void declareDrt(const FrameDesc& frame, const OutputSetup& output);
    /// Stages 7 and 8: the overlay, then the output encoding of `ids.hudless`, or of black when
    /// that is invalid.
    [[nodiscard]] Result<void> declareEncode(const FrameTarget& target);
    /// Declares the readbacks, executes the graph and records the readback request.
    [[nodiscard]] Result<void> executeFrame(const FrameTarget& target, std::uint32_t slotIndex,
                                            const Vec3d& origin);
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

/// A material's GPU record from its description (renderer.cpp); errors for unknown images.
[[nodiscard]] Result<Renderer::Impl::MaterialGpu> makeMaterial(const Renderer::Impl& impl,
                                                               const MaterialDesc& m);

/// Hash of everything about a light that affects lighting, in world space.
[[nodiscard]] std::uint64_t lightKey(const LightDesc& l);
/// Hash of a frame's lightKey()s and its environment.
[[nodiscard]] std::uint64_t lightingKey(std::span<const std::uint64_t> lightKeys,
                                        const EnvironmentDesc& environment);

/// Layout of `mesh`'s buffer with or without the fine page (meshes.cpp).
[[nodiscard]] MeshPlacement placeMesh(const MeshResource& mesh, bool fine);
/// Points the mesh record and BLAS inputs at `mesh.buffer`, laid out as `at` (meshes.cpp).
void bindMesh(const rhi::Device& device, MeshResource& mesh, const MeshPlacement& at, bool fine);

/// Bindless storage slot of a graph texture.
[[nodiscard]] inline std::uint32_t storageSlot(const rg::PassContext& context, rg::TextureId id) {
    return context.device().storageIndex(context.texture(id));
}

} // namespace kagami::renderer
