// SPDX-License-Identifier: Apache-2.0
#pragma once

// Private state of kagami::renderer::Renderer, shared by its translation units.

#include "acoustics.hpp"
#include "dynamic_resolution.hpp"
#include "exposure.hpp"
#include "frame_ids.hpp"
#include "pipelines.hpp"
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

[[nodiscard]] inline gpu::Float4x4 toGpu(const Mat4& m) {
    gpu::Float4x4 r{};
    for (std::size_t i = 0; i < 4; ++i) {
        r.rows[i] = {m.rows[i].x, m.rows[i].y, m.rows[i].z, m.rows[i].w};
    }
    return r;
}

/// The vertical field of view that levels of detail and vendor code take for `camera`. An
/// orthographic view counts as one of 1 radian from FrameConstants::orthographicDistance, where the
/// pixels are as large (docs/orthographic.md).
[[nodiscard]] inline float equivalentFov(const CameraDesc& camera) {
    return camera.orthographicHeight > 0.0F ? 1.0F : camera.verticalFov;
}

/// Whether `view` uses the ray-free editor solid shading path (RFC 0006 §3.8).
[[nodiscard]] constexpr bool isSolidView(DebugView view) noexcept {
    return view == DebugView::Solid || view == DebugView::SolidEntity;
}

/// Where the scene goes in the target.
[[nodiscard]] inline TargetRect sceneRect(const FrameTarget& target) {
    return target.viewport.value_or(TargetRect{.extent = target.extent});
}

/// Meters; 0 for a perspective view.
[[nodiscard]] float orthographicDistance(const CameraDesc& camera);
/// FrameConstants::eye.
[[nodiscard]] gpu::Float4 homogeneousEye(const CameraDesc& camera);

[[nodiscard]] Mat4 viewProjection(const CameraDesc& camera, const Vec3d& origin, float aspect);
/// Inverse of the camera-at-origin view-projection: inverse(view) * inverse(projection).
[[nodiscard]] Mat4 inverseViewProjection(const CameraDesc& camera, float aspect);

struct Renderer::Impl {
    Impl(rhi::Device& d, FogGrid fogGrid) : device(&d), graph(&d), fog(fogGrid) {}

    rhi::Device* device;
    rg::RenderGraph graph;
    Pipelines pipelines;
    LightingPipelines lighting; ///< Selected for all mesh instances by gatherInstances().
    /// Set once the first frame has waited for every pipeline build.
    bool pipelinesReady = false;
    /// A lamp among many stepped, or a glowing surface went on or off: what it lights starts over.
    bool lampsSwitch = false;
    bool lampStepped = false; ///< A lamp among many did, in the last frame that was drawn.
    rhi::SamplerHandle sampler;
    rhi::SamplerHandle clampSampler; ///< Linear, clamp to edge.
    /// Frames of dense cache training left after a clear. Here it fills a padding hole.
    std::uint32_t coldCacheFrames = 0;
    /// AcesParams of one display transform and output primaries (host-visible).
    struct AcesBuffer {
        float peakNits = 0.0F;
        color::RgbColorSpace limiting;
        bool hdr = false;
        rhi::BufferHandle buffer;
    };
    std::vector<AcesBuffer> aces;       ///< Bounded, last used last (display.cpp).
    detail::ExposureState autoExposure; ///< exposure.cpp
    detail::AcousticState acoustics;    ///< acoustics.cpp
    /// BSDF compensation LUTs (docs/rendering.md §3.1), written by the first frame's bsdf_luts
    /// pass.
    rhi::BufferHandle bsdfLuts;
    /// World-space radiance cache (docs/rendering.md §5.1), created by the first frame.
    rhi::BufferHandle radianceCache;
    rhi::BufferHandle cacheStaging;
    bool bsdfLutsWritten = false;
    bool cacheWritten = false; ///< The radiance cache buffers hold zeroed or trained contents.
    /// The radiance cache restarts at the next frame that uses it: this one, or the first after
    /// Converge frames.
    bool clearCache = false;
    /// The lighting stepped (see historyLighting): it changed by more than lights that glide
    /// (lightsGlide()). A step restarts the radiance cache, and after a frame without one also the
    /// upscaler. A light that steps in every frame keeps its history, or its pixels would never
    /// accumulate. Of the last rendered frame, and of the one being rendered.
    bool lightingStepped = false;
    bool frameLightingSteps = false;
    Accumulation lastAccumulation = Accumulation::Temporal;

    HandlePool<MeshResource, MeshTag> meshes{4096};
    HandlePool<ImageResource, ImageTag> images{4096};
    /// A material's record and its parallel extension and toon record (same index in the uploaded
    /// arrays).
    struct MaterialGpu {
        gpu::MaterialRecord record;
        gpu::MaterialExtension extension;
        gpu::ToonRecord toon;
        std::array<ImageId, 22> images; ///< Sampled images, so removeImage can refuse them.
        MaterialDesc desc; ///< Rebuilds the record when a streamed image moves to a new slot.
    };
    HandlePool<MaterialGpu, MaterialTag> materials{4096};
    /// Live meshes in insertion order; uploaded mesh and material arrays use Handle::index().
    std::vector<MeshId> meshOrder;
    std::uint32_t materialCount = 0; ///< Of the uploaded arrays: past the highest index so far.
    /// Of the colour that the network reads, and so of its history. Here it fills a padding hole.
    float networkExposure = 1.0F;

    std::vector<PendingBuffer> pendingBuffers;
    std::vector<PendingImage> pendingImages;
    std::vector<PendingNeuralSet> pendingNeuralSets;
    ResidencyState streaming;
    /// One BLAS LOD of a mesh, or a static batch.
    struct BlasRef {
        MeshId mesh;
        std::uint32_t lod = 0;
        std::uint32_t batch = kNoIndex; ///< StaticBatches::batches index.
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
    /// The skinned instances of this frame (skinning.cpp).
    struct Posing {
        std::vector<PosedInstance> instances;
        std::vector<std::uint64_t> paletteOffsets; ///< Per FrameDesc::poses entry.
        std::vector<rg::BufferId> sources;         ///< SkinResource::buffer of their meshes.
        BlasScratch scratch; ///< Like blasScratch, on the async compute queue.
        std::uint32_t vertexCount = 0;
        GpuStats::Skinning stats; ///< Of the last submitted frame.
    } posing;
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
    StaticBatches staticBatches;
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
    std::vector<std::uint32_t> scratchTraceInstances; ///< FrameConstants::traceInstances.
    std::vector<gpu::MeshRecord> scratchMeshes;
    // Persistent material CPU arrays indexed by handle; updated at the material mutations.
    // writeScene still copies them into each slot's own scene buffer.
    std::vector<gpu::MaterialRecord> scratchMaterials;
    std::vector<gpu::MaterialExtension> scratchMaterialExtensions;
    std::vector<gpu::ToonRecord> scratchToonMaterials; ///< Empty without a toon key light.
    std::vector<gpu::LightRecord> scratchLights;
    std::vector<std::uint32_t> scratchRayLights;
    std::vector<ResidencyState::FitItem> scratchFitItems;    ///< updateStreaming
    std::vector<ResidencyState::FitItem> scratchFitRequests; ///< updateStreaming
    std::vector<ResidencyState::PageItem> scratchPageItems;  ///< updateMeshStreaming
    std::vector<ResidencyState::BlasItem> scratchBlasItems;  ///< updateBlasResidency
    std::vector<std::uint8_t> scratchStaleImages;            ///< updateStreaming
    /// Particles of a real-time frame, back to front (docs/rendering.md §9.3).
    std::vector<gpu::ParticleRecord> scratchParticles;
    std::vector<gpu::DecalRecord> scratchDecals;
    std::vector<gpu::MirrorRecord> scratchMirrors;
    std::vector<gpu::MirrorLight> scratchMirrorLights;
    MirrorHistory mirrorHistory;
    std::vector<gpu::FogVolumeRecord> scratchFogVolumes;
    /// This frame's graph ids of every created BLAS (BlasLevel::graphIndex; declareUploads).
    std::vector<rg::AccelerationStructureId> scratchBlas;
    // Pass callbacks record serially; uploads and refits reuse these descriptor arrays.
    std::vector<rhi::BlasBuild> scratchBlasBuilds;
    std::vector<rhi::BlasTriangles> scratchRefitTriangles;
    EmitterTable emitterTable;
    AtmosphereResources atmosphere;
    FogResources fog;
    std::uint32_t jitterIndex = 0; ///< Halton phase of this frame.

    std::array<FrameSlot, rhi::kFramesInFlight> slots{};
    /// lightingKey() of the frame the radiance cache was written for, and of the frame being
    /// rendered. A lighting change clears the cache, whose stored radiance would otherwise outlive
    /// the light that produced it.
    std::uint64_t historyLighting = 0;
    std::uint64_t frameLighting = 0;
    /// lightKey() of every light of the same two frames: which ones LightRecord::changed marks.
    std::vector<std::uint64_t> historyLightKeys;
    std::vector<std::uint64_t> frameLightKeys;
    /// The lights of the same two frames, for where they were and how far they moved.
    std::vector<LightDesc> historyLights;
    std::vector<LightDesc> frameLights;
    /// Extents the graph blocks and every extent-dependent history below were allocated for.
    /// releaseExtentTargets() retires them together when a frame needs others.
    struct TargetExtents {
        platform::Extent internal;
        platform::Extent native;
        bool operator==(const TargetExtents&) const = default;
    } targetExtents;
    std::array<HistoryTexture, 2> history{}; ///< accumulation.cpp: Rgba32Float ping-pong.
    std::uint32_t historyParity = 0;
    /// Native ping-pong histories (taau.cpp) of the albedo, or of the solid view, created by the
    /// first upscaled frame. taauValid when the previous frame wrote taauHistory[historyParity],
    /// and `upscaler` its own history.
    std::array<HistoryTexture, 2> taauHistory{};
    bool taauValid = false;
    /// Of a neural() frame, with taauHistory and as valid as that (network.cpp): the light that the
    /// network made, held steady, and where the light comes from (gpu::LightWayParams).
    std::array<HistoryTexture, 2> steadyLight{};
    std::array<HistoryTexture, 2> lightWays{};
    /// Of NativeSurfaces frames, as valid as taauHistory (native.cpp): the image, and the distances
    /// of its surfaces.
    std::array<HistoryTexture, 2> colorHistory{};
    std::array<HistoryTexture, 2> nativeDepths{};
    bool nativeSurfaces = false; ///< This frame has NativeSurfaces, and neural() light.
    bool upscaled = false;       ///< This frame has a native image of its own.
    bool reconstructs = false;   ///< `upscaler` makes it: a Temporal frame that is lit.
    Upscaler upscaler = Upscaler::Oidn;
    Upscaler historyUpscaler = Upscaler::Oidn; ///< The one that wrote its history.
    /// This frame's network takes the light without the albedo.
    [[nodiscard]] bool neural() const { return reconstructs && upscaler == Upscaler::Oidn; }
    bool refracting = false; ///< This frame has refracting instances (translucent_prepass).
    bool toonValid = false;  ///< The previous frame wrote the [historyParity] set of toon.cpp.
    /// FitMemory: the render scale in sixteenths, and the target extent it was found for.
    std::uint32_t fitSteps = kMostFitSteps;
    platform::Extent fitExtent;
    /// Key-light visibility of toon surfaces (toon.cpp, Rg16Float), created by the first frame with
    /// one; toonValid when the previous frame wrote toonHistory[historyParity].
    std::array<HistoryTexture, 2> toonHistory{};
    std::array<HistoryBuffer, 2> toonSurfaces{}; ///< gpu::ToonSurface per pixel, with them.
    float taauMaxHistory = 16.0F;                ///< max(16, phaseCount).
    gpu::Float2 jitter{};                        ///< Internal pixels (gpu::FrameConstants::jitter).
    gpu::Float2 nativeJitter{};                  ///< Native pixels, of NativeSurfaces.
    platform::Extent prevInternalExtent;         ///< Of the previous frame (commitHistories).
    DynamicResolution dynamicResolution; ///< nominal == 0 when the previous frame did not run it.

    FrameIds ids;
    SceneLayout scene;
    /// VisBuffer draws in bucket order, DrawSlot i for visDraws[i]; instance_cull fills each
    /// from its taskBase.
    std::vector<VisDraw> visDraws;
    std::uint32_t cullItemCount = 0;
    /// The VisBuffer draws' cull items, first in scratchCullItems; phase 2 tests only these.
    std::uint32_t visCullItems = 0;
    std::uint32_t drawSlotCount = 0;    ///< visDraws plus one per translucent draw.
    std::uint32_t taskCapacity = 0;     ///< TaskItems the frame's cull items can append.
    std::uint64_t meshletLists = 0;     ///< Offset of the lists in FrameIds::meshlets.
    std::uint32_t visMeshlets = 0;      ///< Entries of the lists of visDraws in one phase.
    std::uint32_t meshletEntries = 0;   ///< Of the lists of all draws. Only grows.
    float lodScale = 0.0F;              ///< MeshletCullParams::lodScale of the VisBuffer draws.
    std::uint32_t view = gpu::kViewLit; ///< DrtParams::view. Here it fills a padding hole.
    /// Phase 2's draw slots follow the drawSlotCount phase-1 ones, its task items the
    /// taskCapacity phase-1 ones, its meshlet lists the visMeshlets entries of phase 1.
    OcclusionState occlusion;
    /// Translucent instances of a real-time frame, back to front, after the VisBuffer buckets.
    std::vector<TranslucentDraw> translucentDraws;
    /// The last ones in scratchTlasInstances, which tlasTransmissive also holds; nonzero sets
    /// gpu::kFrameTransmissive.
    std::uint32_t transmissiveInstances = 0;
    /// Some instance carries gpu::kInstanceMoving, or the lights or environment changed.
    bool dynamicLighting = false;
    bool toonPass = false;        ///< This frame shades toon surfaces: toonInView().
    bool networkUpscaled = false; ///< The frame being recorded: the evaluation succeeded.
    HistoryTexture presentUi;     ///< The UI of a swapchain with generated frames.
    platform::Extent presentUiExtent;
    platform::Extent
        networkExtent{};            ///< What a vendor's upscaler writes; a network only the light.
    bool menuShown = false;         ///< Menu-only frames followed the last 3D frame.
    bool ultraTransmission = false; ///< FrameDesc::ultraTransmission of this frame.
    /// FrameDesc::subsurface and some instance's material has gpu::kMaterialSubsurface (§14).
    bool subsurfacePass = false;
    /// The particles draw after the first `particleOrder` translucentDraws: their centroid sorts
    /// among the instances like one more instance.
    std::size_t particleOrder = 0;
    std::uint32_t instanceCount = 0;
    std::uint32_t tlasInstanceCount = 0; ///< Instances in the TLAS (docs/geometry.md §5.1).
    std::uint32_t lastTriangles = 0;
    /// Of the light near the camera, that of emitters that moved or changed (trackLighting()).
    float movingLightShare = 0.0F;
    float cacheFadeShare = 0.0F; ///< The same for cacheKept(), which lets it fall off.
    std::uint64_t frameAddress = 0;
    std::uint64_t nativeAddress = 0; ///< FrameConstants of the native extent, for NativeSurfaces.
    /// What the culls and the first VisBuffer are of: the native pixels, if they have surfaces.
    [[nodiscard]] std::uint64_t geometryAddress() const {
        return nativeSurfaces ? nativeAddress : frameAddress;
    }
    [[nodiscard]] platform::Extent geometryExtent() const {
        return nativeSurfaces ? nativeExtent : frameExtent;
    }
    platform::Extent frameExtent; ///< Internal extent.
    /// Allocated extent of the internal targets and histories: the nominal scale's, so a dynamic
    /// scale change never reallocates (§2.1). Equals frameExtent without dynamic resolution.
    platform::Extent allocExtent;
    std::uint32_t giBlock = 0;             ///< finestGiBlock, or coarser to hold the frame budget.
    std::uint32_t finestGiBlock = 0;       ///< FrameDesc::giBlock, which sizes the targets.
    std::array<std::uint32_t, 2> groups{}; ///< 8x8 compute workgroups covering frameExtent.
    /// The radiance cache in one frame.
    struct CacheFrame {
        bool fogFirst = false; ///< The fog precedes the training, which uses this frame's.
        bool settled = false;  ///< It holds the light of earlier frames.
        std::uint32_t tile = 0;
        float kept = 1.0F;
        float stagingExposure = 0.0F;
    };
    std::optional<CacheFrame> lateCache; ///< For finishRadianceCache() to resolve.
    platform::Extent nativeExtent;       ///< Of the viewport; frameExtent without upscaling.
    platform::Extent outputExtent;       ///< Of the frame target.
    std::array<std::uint32_t, 2> nativeGroups{};
    /// FrameConstants::exposure of what gi_trace or fog_inject left in cacheStaging; 0: nothing.
    float cacheStagedExposure = 0.0F;
    ReadbackRequest readback;
    Readback frameReadbacks = Readback::None; ///< The declared frame's FrameTarget::readbacks.
    /// The display-linear image for SceneMode::ShowHeld.
    struct HeldScene {
        rhi::TextureHandle texture;
        platform::Extent extent;
        bool written = false;
    };
    HeldScene held;
    struct HeldDisplay {
        rhi::TextureHandle texture;
        platform::Extent extent;
        rhi::Format format{};
        rhi::DisplayEncoding encoding{};
        TargetRect viewport;
        float paperWhite = 0;
        bool testPattern = false;
        bool written = false;
    };
    HeldDisplay heldDisplay;
    rg::TextureId heldDisplayFrame;
    HeldScene heldRadiance;  ///< Linear Rec.2020 nits of the last RenderAndHold frame.
    HeldScene heldReference; ///< Linear Rec.2020 nits of the last Converge frame (ED5 split).
    bool wasSolid = false;   ///< Last submitted 3D frame used the editor solid view.
    DebugView lastView = DebugView::Lit;
    bool lastUsedSolidView = false;
    bool lastBuiltAccelerationStructures = false;
    bool lastTracedRays = false;
    bool frameBuiltAccelerationStructures = false;
    bool frameTracedRays = false;

    // Per-frame push constants, written while declaring and read by pass callbacks.
    gpu::EncodeParams encode{};
    gpu::DofParams dof{};               ///< Slots filled per pass.
    gpu::MotionBlurParams motionBlur{}; ///< Slots filled per pass.
    std::array<std::uint32_t, 2> pickPixel{};
    std::array<std::uint32_t, 2> probePixel{};

    ~Impl();
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    /// Queues every pipeline build on the device's job system and returns without waiting.
    [[nodiscard]] Result<void> createPipelines(std::string_view shaderDirectory);
    /// Waits once for the builds queued by createPipelines(); later calls return immediately.
    [[nodiscard]] Result<void> waitPipelines();
    [[nodiscard]] Result<PipelineProgress> pollPipelines();
    [[nodiscard]] Result<MeshId> addMesh(const MeshData& data);
    [[nodiscard]] Result<ImageId> addImage(const ImageData& image);
    [[nodiscard]] Result<std::vector<ImageId>> addNeuralTextureSet(const NeuralTextureSetDesc& set);

    /// Recreates the slot's TLAS and instance buffers when they hold fewer than `count` instances.
    [[nodiscard]] Result<void> reserveTlas(FrameSlot& slot, std::uint32_t count) const;
    /// Recreates `buffer` when `capacity` is below desc.size, at least doubling it.
    [[nodiscard]] Result<void> reserveBuffer(rhi::BufferHandle& buffer, std::uint64_t& capacity,
                                             rhi::BufferDesc desc) const;
    /// Points `constants` at the slot's emitter table copy, rewriting it after a rebuild.
    [[nodiscard]] Result<void> writeEmitters(FrameSlot& slot, gpu::FrameConstants& constants);
    [[nodiscard]] Result<void> uploadEmitterMeshes();
    /// The environment members of `constants`; InvalidArgument for an unusable map.
    [[nodiscard]] Result<void> writeEnvironment(const EnvironmentDesc& environment,
                                                gpu::FrameConstants& constants) const;
    /// Writes the slot's scene buffer (growing it and the cull buffer) and fills `scene`,
    /// frameAddress.
    [[nodiscard]] Result<void> writeScene(const FrameDesc& frame, platform::Extent extent,
                                          std::uint32_t slot);
    /// Empties what gatherInstances() fills.
    void clearInstances();
    /// Fills scratchInstances, scratchCullItems (bucket by bucket, with visDraws) and
    /// scratchTlasInstances from the frame's instances, and counts lastTriangles.
    [[nodiscard]] Result<void> gatherInstances(const FrameDesc& frame, const Vec3d& origin,
                                               std::uint32_t slotIndex);
    /// What gatherInstances() needs of an instance's geometry: its mesh's, or that of its pose.
    struct InstanceGeometry {
        std::uint32_t mesh = 0; ///< scratchMeshes index.
        Vec3 boundsCenter;
        rhi::AccelerationStructureHandle posedBlas; ///< Invalid for a rigid mesh.
        bool moving = false;                        ///< The pose changed since the last frame.
    };
    // skinning.cpp (docs/animation.md §4).
    /// Creates mesh.skin for MeshData::influences and returns the upload of its buffer, which the
    /// caller queues.
    [[nodiscard]] Result<PendingBuffer> addSkin(const MeshData& data, MeshResource& mesh);
    void destroySkin(const SkinResource& skin) const;
    [[nodiscard]] SkinResource& skinOf(MeshId id);
    /// Forgets the skinned instances of the last gatherInstances().
    void beginPoses();
    /// Adds an instance of a skinned mesh to posing.instances, with its MeshRecord and its BLAS.
    [[nodiscard]] Result<InstanceGeometry> poseInstance(const FrameDesc& frame,
                                                        const InstanceDesc& desc,
                                                        MeshResource& mesh, std::uint32_t slotIndex,
                                                        bool solid = false);
    /// After gatherInstances: sizes the slot's PosedVertices, points the records at them, writes
    /// the palettes and drops the BLAS that no instance uses any more.
    [[nodiscard]] Result<void> preparePoses(const FrameDesc& frame, std::uint32_t slotIndex);
    /// Declares skin and (when `refitBlas`) refit_blas and appends the posed BLAS to scratchBlas.
    [[nodiscard]] Result<void> declareSkinning(const FrameSlot& slot, std::uint32_t slotIndex,
                                               bool refitBlas = true);
    void recordSkin(rg::PassContext& c);
    [[nodiscard]] Result<void> declareRefits(std::uint32_t slotIndex);
    /// Builds or refits the BLAS of posing.instances [begin, end).
    void recordRefits(rg::PassContext& c, std::size_t begin, std::size_t end,
                      std::uint32_t slotIndex);
    /// After a submitted frame: its structures are built.
    void commitPoses(std::uint32_t slotIndex);
    /// Grows `scratch` to its need and imports it. It is not a graph transient: that would change
    /// the graph's memory plan, and a new plan waits for the GPU
    /// (RenderGraph::Impl::preparePhysical).
    [[nodiscard]] Result<rg::BufferId> importScratch(BlasScratch& scratch, rhi::QueueType queue,
                                                     std::string_view name);
    /// Appends the bucket chunks' and translucent draws' cull items to scratchCullItems with
    /// their slots and task bases; sets visDraws, drawSlotCount and taskCapacity.
    void layoutCullItems();
    /// translucent.cpp: fills scratchParticles and particleOrder, after gatherInstances.
    [[nodiscard]] Result<void> gatherParticles(const FrameDesc& frame, const Vec3d& origin);
    [[nodiscard]] Result<void> gatherDecals(const FrameDesc& frame, const Vec3d& origin);
    [[nodiscard]] bool isMirror(MaterialId id) const; ///< mirror_lights.cpp
    /// mirror_lights.cpp: fills scratchMirrors, scratchMirrorLights and their counts, after
    /// gatherInstances; `lights` holds the directional lights first.
    [[nodiscard]] Result<void> gatherMirrors(const FrameDesc& frame, const Vec3d& origin,
                                             std::span<const gpu::LightRecord> lights,
                                             gpu::FrameConstants& constants);
    /// fog.cpp: fills scratchFogVolumes.
    [[nodiscard]] Result<void> gatherFogVolumes(const FrameDesc& frame, const Vec3d& origin);
    /// Fills InstanceRecord::emitter, refreshes emitterTable and the selection constants.
    /// `lights` must hold the directional lights first.
    void buildEmitters(std::span<gpu::InstanceRecord> instanceRecords,
                       std::span<const InstanceDesc> instanceDescs,
                       std::span<const gpu::LightRecord> lights, bool sky,
                       gpu::FrameConstants& constants);
    [[nodiscard]] double movingShare(std::span<const gpu::InstanceRecord> instanceRecords,
                                     std::span<const InstanceDesc> instanceDescs,
                                     std::span<const gpu::LightRecord> lights) const;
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
    /// Fills the fog fields and flag of the constants, after gatherFogVolumes(). Activates the
    /// froxel fog when the frame has a medium and is not a Converge one, creating its volumes on
    /// first use.
    [[nodiscard]] Result<void> prepareFog(const FrameDesc& frame, gpu::FrameConstants& constants);
    void setFogGrid(FogGrid grid);
    void destroyFog() const;
    /// Imports the fog volumes into the graph, before the radiance cache reads the history.
    void importFog();
    /// fog_inject and fog_integrate; `reset` drops the history.
    void declareFog();
    /// Declares the fog reads of a pass that calls applyFroxelFog.
    void readFog(rg::PassBuilder& pass) const;
    /// Traces where the directional lights reach the fog (light_shafts.slang).
    void declareShaftMaps();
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
    void releasePendingNeuralSet(const PendingNeuralSet& pending);
    void cancelPendingNeuralImage(ImageId id);
    void declareNeuralDecodes(std::vector<rg::TextureId>& publishedTextures);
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
        /// Instances count as no nearer: the near plane, or orthographicDistance().
        float nearest = 0.0F;
        /// Orthographic views: the direction along which distance does not count, or 0.
        Vec3 axis;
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
    /// Puts the gathered instance `index` into the TLAS with `blas`.
    void traceInstance(std::uint32_t index, const InstanceDesc& desc,
                       const InstanceRouting& routing, rhi::AccelerationStructureHandle blas);
    /// Puts the static batches of this frame into the TLAS, and the members they leave alone.
    void traceBatches(const FrameDesc& frame, RtView& rt, const Vec3d& origin);
    /// Notes that an instance of angular size `angle` in the TLAS wants BLAS LOD `lod`, and
    /// provides it or a coarser one.
    void wantBlas(MeshId id, MeshResource& mesh, std::uint32_t lod, float angle, RtView& rt);
    /// Whether BLAS LOD `lod` of `mesh` exists, creating it within `rt.budget` when the
    /// AccelerationStructures budget holds it.
    [[nodiscard]] bool provideBlas(MeshId id, MeshResource& mesh, std::uint32_t lod, RtView& rt);
    /// Creates BLAS LOD `lod` of `mesh` (BlasState::Pending); the caller queues it.
    [[nodiscard]] Result<void> createBlas(MeshResource& mesh, std::uint32_t lod) const;
    /// The structure behind `ref`.
    [[nodiscard]] BlasLevel& blasLevel(BlasRef ref);
    // static_batches.cpp (docs/geometry.md §5.3).
    /// Whether the stationary instance of `key` moves now (`moving`) or ever has: no batch then.
    [[nodiscard]] bool restless(std::uint64_t key, bool moving);
    /// Notes the stationary instance `index` of this frame under `key`. True: it is the member of a
    /// batch, which traces it if the batch is whole (updateBatches()).
    [[nodiscard]] bool joinBatch(std::uint64_t key, const InstanceDesc& desc, MeshResource& mesh,
                                 bool opaque, std::uint32_t index);
    /// After joinBatch() for every instance: drops the batches that miss a member, plans new ones
    /// and creates the next.
    void updateBatches();
    /// Before the first joinBatch() of a frame.
    void beginBatches();
    void buildBatch(std::uint32_t index);
    void dropBatch(std::uint32_t index);
    void dropBatchesOf(MeshId mesh);
    /// Declares the upload and (when `buildBlas`) BLAS passes for pending resources and imports
    /// every BLAS of a mesh into scratchBlas, which the TLAS build reads.
    [[nodiscard]] Result<void> declareUploads(bool buildBlas = true);
    /// Retires the graph's transients and every history of targetExtents, and drains them, before
    /// anything is allocated for the new extents: a resize then needs one extent's targets (#278).
    [[nodiscard]] Result<void> releaseExtentTargets();
    /// Accumulation::Mean and Converge (accumulation.cpp).
    [[nodiscard]] Result<void> ensureAccumulation(platform::Extent extent);
    [[nodiscard]] Result<void> ensureRadianceCache();
    [[nodiscard]] Result<void> renderFrame(const FrameDesc& frame, const FrameTarget& target);
    /// SceneMode::ShowHeld and SceneMode::None.
    [[nodiscard]] Result<void> renderOverlay(const FrameTarget& target);
    [[nodiscard]] Result<FrameReadback> takeReadback();

    [[nodiscard]] gpu::GBufferSlots gbufferSlots(const rg::PassContext& context) const;
    [[nodiscard]] gpu::SignalSlots signalSlots(const rg::PassContext& context) const;
    /// Declares the reads of the albedos that a lighting pass divides its light by.
    void readAlbedos(rg::PassBuilder& pass) const;
    /// Takes over what the acoustics pass of an earlier frame found (docs/audio.md §7).
    void updateAcoustics(std::uint32_t slotIndex);

private:
    // Frame declaration steps (frame.cpp), in pass order.
    /// `concurrent`: passes of both queues use it at once.
    [[nodiscard]] rg::TextureId createTarget(rhi::Format format, rhi::TextureUsage usage,
                                             std::string_view name, bool concurrent = false);
    [[nodiscard]] rg::TextureId createNativeTarget(rhi::Format format, rhi::TextureUsage usage,
                                                   std::string_view name);
    void declareTlas(const FrameSlot& slot);
    /// instance_cull (cull.cpp): resets the draw slots and appends the visible task items.
    void declareInstanceCull(const FrameSlot& slot);
    /// The task items of one DrawSlot for declareMeshletCull.
    void cullSlot(rg::PassContext& c, std::uint32_t slot, std::uint32_t taskBase,
                  const MeshletList& list, std::uint32_t phase, bool translucent) const;
    /// Lists the meshlets to draw for every slot of `phase` (cull.cpp).
    void declareMeshletCull(std::string_view name, std::uint32_t phase);
    /// The list that the chunks of a bucket fill in phase 2, `late`, or before.
    [[nodiscard]] MeshletList visList(const VisDraw& draw, bool late) const;
    [[nodiscard]] gpu::VisBufferParams meshDraw(rg::PassContext& c, const MeshletList& list,
                                                std::uint64_t frame) const;
    /// The indirect mesh draw of `list` with its push constants, on the frame constants at `frame`;
    /// the pass declares readCull.
    void drawMeshlets(rg::PassContext& c, const MeshletList& list, std::uint64_t frame) const;
    void readCull(rg::PassBuilder& pass) const;
    /// A VisBuffer with its depth.
    struct VisTarget {
        rg::TextureId* visibility = nullptr; ///< Of FrameIds, which a pass moves on.
        rg::TextureId* depth = nullptr;
        std::uint64_t frame = 0;
        platform::Extent extent;
    };
    /// Of the geometry passes: geometryExtent().
    [[nodiscard]] VisTarget geometryTarget();
    /// Draws the lists of the first cull phase, of phase 2, `late`, or of both into `target`
    /// (frame.cpp). Clears it unless it draws the late ones alone.
    void declareVisBuffer(std::string_view name, const VisTarget& target, bool early, bool late);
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
    void declareGeometry(Readback readbacks);
    /// Generates the BSDF compensation LUTs on the first frame.
    void declareBsdfLuts();
    /// Compute material resolve over the Visibility Buffer.
    [[nodiscard]] gpu::ResolveParams resolveParams(const rg::PassContext& c) const;
    void declareResolve();
    /// What flat mirrors show, in place of their surfaces; after declareResolve().
    void declareMirrors();
#if !defined(KAGAMI_SHIPPING) || !KAGAMI_SHIPPING
    /// Ray-free headlight shading of the resolved G-buffer (RFC 0006 §3.8).
    void declareSolid(bool entityColor);
#endif
    /// Temporal and Mean: the light of each surface. Converge: the reference path tracer, which
    /// writes `ids.radiance`.
    void declareLighting(bool reference);
    /// Next-event estimation (direct_light.cpp).
    void declareLightTiles();
    void declareDirectLight();
    /// Radiance cache, GI and specular rays (indirect.cpp).
    void declareCacheClear(bool table);
    /// The share of their samples that the cells of the radiance cache keep in this frame.
    [[nodiscard]] float cacheKept(bool cleared);
    void finishRadianceCache();
    [[nodiscard]] CacheFrame beginRadianceCache();
    void declareCacheUpdate(const CacheFrame& cache);
    void declareCacheResolve(const CacheFrame& cache);
    void declareDirectAndIndirect();
    /// The rays that a tracing pass follows (Tier of shaders/common/ray_queue.slang).
    enum class Rays : std::uint8_t { Quick, Shade, Full };
    [[nodiscard]] RayQueue createRayQueue(std::uint64_t rays, std::string_view name);
    static void useQueue(rg::PassBuilder& pass, RayQueue& queue, Rays rays);
    /// The queued rays of `rays`, with the pipeline bound.
    static void dispatchQueue(rg::PassContext& c, const RayQueue& queue, Rays rays);
    void declareSpecTrace(Rays rays);
    void declareSubsurface();
    void declareGiTrace(Rays rays); ///< One ray for each block of pixels.
    /// Puts the light of each surface together as `ids.radiance`.
    void declareLightCompose();
    /// Mean and Converge: the 1/N mean, in place of `ids.radiance`.
    void declareAccumulation(const FrameDesc& frame);
    /// Fills scratchMeshes, indexed as the instances' mesh.
    void gatherMeshes();
    /// Fills scratchToonMaterials and returns the index in the uploaded lights of the frame's toon
    /// key light. gpu::kNoToonKey, with an empty table, where toon materials stay physical.
    [[nodiscard]] Result<std::uint32_t> gatherToon(const FrameDesc& frame);
    /// Whether a toon-shaded instance may be on screen; after writeScene() filled the scratch
    /// records and the camera planes.
    [[nodiscard]] bool toonInView(const gpu::FrameConstants& constants) const;
    [[nodiscard]] Result<void> ensureToonHistory(platform::Extent extent);
    void retireToonHistory();
    /// Temporal and Mean (toon.cpp): adds the key light of toon surfaces to the emission signal.
    void declareToon(const FrameDesc& frame, bool reset);
    [[nodiscard]] Result<void> prepareFrameHistories(const FrameDesc& frame);
    [[nodiscard]] Result<void> ensureUpscalerHistory();
    /// At a new target extent: back to the highest scale of FitMemory.
    void beginFitScale(const FrameDesc& frame, const FrameTarget& target);
    /// The setting that this frame jitters and scales with, or null for neither.
    [[nodiscard]] std::optional<Upscale> resolveUpscaling(const FrameDesc& frame,
                                                          const FrameTarget& target) const;
    /// After an OutOfMemory frame: whether FitMemory has a lower scale to retry at, now selected.
    [[nodiscard]] bool lowerFitScale(const FrameDesc& frame, const FrameTarget& target);
    void updateJitter(std::uint32_t phases);
    /// Sets nativeJitter, and moves `jitter` so that the internal samples are native ones where the
    /// native extent is a multiple: their light is that of a native pixel.
    void alignJitter();
    /// Prepares the network of a frame that `reconstructs`: Upscaler::Oidn where `upscaler` cannot
    /// run.
    [[nodiscard]] Result<void> prepareUpscaler(const CameraDesc& camera);
    /// Picks this frame's extents and jitter, before writeScene().
    [[nodiscard]] Result<void> beginUpscaling(const FrameDesc& frame,
                                              const FrameTarget& frameTarget);
    /// Dynamic resolution: this frame's scale from the lighting time of frame N−2.
    /// Sets giBlock as well.
    [[nodiscard]] float controlScale(const Upscale& upscale);
    /// Sets `ids.output`: `ids.radiance`, or in an upscaled frame its native image.
    void declareUpscaler(const CameraDesc& camera, bool reset);
    /// Accumulates images without light and noise at the native extent: `ids.tint` for the network,
    /// or else the solid view, as `ids.output`.
    void declareTaau(bool valid);
    /// The network (network.cpp): `ids.radiance` to `ids.output`.
    void declareReconstruction(const CameraDesc& camera, bool valid);
    /// Sets ids.networkDepth and ids.networkMotion. Returns `color` once written, if it is valid.
    rg::TextureId declareNetworkInputs(rg::TextureId color);
    /// Takes the albedo out of `color`, after declareNetworkInputs(). Sets ids.guides and ids.tint.
    rg::TextureId declareNetworkGuides(rg::TextureId color);
    /// Sets ids.lightWays, for declareNetworkGuides().
    void declareLightWays(bool valid);
    /// The network's light `result`, which it made of `color`, held steady over frames.
    [[nodiscard]] rg::TextureId declareSteadyLight(rg::TextureId result, rg::TextureId color,
                                                   bool valid);
    // NativeSurfaces (native.cpp, docs/rendering.md §7.8).
    [[nodiscard]] Result<void> ensureNativeHistory();
    /// Sets ids.native but for its VisBuffer; after declareLightWays().
    void declareNativeSurfaces();
    /// `light`, of the network, on them: `ids.output`.
    void declareNativeImage(rg::TextureId light, rg::TextureId color, bool valid);
    // frame_generation.cpp
    [[nodiscard]] bool generatesFrames(const FrameTarget& target) const;
    void declareFrameGeneration(const FrameDesc& frame, const FrameTarget& target);
    /// The texture that the UI is drawn into for a target that generatesFrames().
    [[nodiscard]] Result<rg::TextureId> importPresentUi();
    /// After the frame's submission: hands the UI to the next Device::present().
    void commitPresentUi(const FrameTarget& target);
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
    void declareTranslucent();
    void declareTranslucentComposite(rg::TextureId translucent);
    /// Gives the glass that followed no path what the pixels beside it show.
    void declareGlassFill();
    void declareGlassImage();
    void declareRefractionPrepass();
    /// The pass of the same name: the nearest refracting surfaces over `target`.
    void declareGlassDraws(const VisTarget& target, rg::TextureId& motion);
    void declareRefractionTrace(Rays rays);
    [[nodiscard]] gpu::TranslucentResolveParams refractionParams(rg::PassContext& c) const;
    void recordRefractionTrace(rg::PassContext& c, Rays rays) const;
    [[nodiscard]] rg::TextureId declareBlending();
    /// Chooses the frame's EV100 (Manual, or the adapted auto-exposure) before writeScene().
    void updateExposure(const FrameDesc& frame, std::uint32_t slotIndex);
    /// Auto-exposure histogram of the final radiance, read back by updateExposure().
    void declareExposure(const FrameDesc& frame, std::uint32_t slotIndex);
    /// Traces FrameDesc::acousticSources, read back by updateAcoustics().
    [[nodiscard]] Result<void> declareAcoustics(const FrameDesc& frame, std::uint32_t slotIndex);
    void destroyAcoustics();
    /// Device address of the AcesParams of `transform` on an SDR or HDR encoding.
    [[nodiscard]] Result<std::uint64_t> acesParams(const DisplayTransform& transform, bool hdr);
    struct OutputSetup {
        DisplayTransform transform;
        std::uint64_t acesAddress = 0;
    };
    [[nodiscard]] Result<void> prepareLitFrame(const FrameDesc& frame, std::uint32_t slotIndex);
    void finishRenderedFrame(const FrameDesc& frame, const FrameTarget& target,
                             std::uint32_t slotIndex, bool solid);
#if !defined(KAGAMI_SHIPPING) || !KAGAMI_SHIPPING
    [[nodiscard]] Result<void> drawSolidGraph(const FrameDesc& frame, const FrameTarget& target,
                                              const OutputSetup& output, FrameSlot& slot,
                                              std::uint32_t slotIndex);
#endif
    void resetSolidLightingState() noexcept;
    [[nodiscard]] Result<void> gatherLitSceneData(const FrameDesc& frame, const Vec3d& origin,
                                                  gpu::FrameConstants& constants,
                                                  gpu::SkyRecord& skyRecord, std::uint32_t& toonKey,
                                                  bool& atmosphereMode);
    [[nodiscard]] Result<void> finalizeLitConstants(const FrameDesc& frame, FrameSlot& slot,
                                                    bool atmosphereMode,
                                                    gpu::FrameConstants& constants);
    /// Allocates, declares and submits the frame at the extents beginUpscaling() picked. A failure
    /// before the submission leaves nothing that a second call in the same device frame repeats.
    [[nodiscard]] Result<void> drawFrame(const FrameDesc& frame, const FrameTarget& target,
                                         const OutputSetup& output, std::uint32_t slotIndex);
    /// Validates the target and resolves the display transform and AcesParams.
    [[nodiscard]] Result<OutputSetup> prepareOutput(const FrameDesc& frame,
                                                    const FrameTarget& target);
    /// Stages 6 to 8.
    [[nodiscard]] Result<void> declareOutput(const FrameDesc& frame, const FrameTarget& target,
                                             const OutputSetup& output);
    /// `held`, made anew when it has another extent than the scene.
    [[nodiscard]] Result<rg::TextureId> importHeld();
    /// An Rgba32Float native radiance copy (`heldRadiance` or `heldReference`), resized on demand.
    [[nodiscard]] Result<rg::TextureId> importHeldRadiance(HeldScene& slot, std::string_view name);
    /// Copies `ids.output` into `slot` and exports it in Compute StorageRead state.
    [[nodiscard]] Result<void> declareHoldRadiance(HeldScene& slot, std::string_view passName,
                                                   std::string_view texName,
                                                   rg::TextureId existing);
    [[nodiscard]] Result<void> declareDrt(const FrameDesc& frame, const FrameTarget& target,
                                          const OutputSetup& output);
    /// Stages 7 and 8: the overlay, then the output encoding of `ids.hudless`, or of black when
    /// that is invalid.
    [[nodiscard]] rhi::RenderingArea prepareHeldDisplay(const FrameTarget& target,
                                                        const TargetRect& viewport,
                                                        float paperWhite, bool generates);
    [[nodiscard]] Result<void> declareOverlay(const OverlayRecorder& overlay,
                                              rhi::RenderingArea area, bool generates);
    void declareEncodePass(rhi::RenderingArea area, bool generates, bool standalone);
    [[nodiscard]] Result<void> declareEncode(const FrameTarget& target);
    /// Declares the readbacks, executes the graph and records the readback request.
    [[nodiscard]] Result<void> executeFrame(const FrameTarget& target, std::uint32_t slotIndex,
                                            const Vec3d& origin);
    /// Sets frameLighting and frameLightingSteps from the lights that writeScene() collected.
    void trackLighting(const EnvironmentDesc& environment);
    /// After a frame executes: marks what it wrote and flips the history parity.
    void commitHistories(Accumulation accumulation);
    [[nodiscard]] Result<ReadbackLayout> declareReadbacks(const FrameTarget& target,
                                                          FrameSlot& slot);
};

/// A material's GPU record from its description (renderer.cpp); errors for unknown images.
[[nodiscard]] Result<Renderer::Impl::MaterialGpu> makeMaterial(const Renderer::Impl& impl,
                                                               const MaterialDesc& m);

/// The record of `toon` without its textures (toon.cpp); errors for parameters out of range.
[[nodiscard]] Result<gpu::ToonRecord> toonRecord(const ToonDesc& toon);

/// Hash of everything about a light that affects lighting, in world space.
[[nodiscard]] std::uint64_t lightKey(const LightDesc& l);
/// Whether `now` are the lights of `before`, each moved and turned by no more than something in
/// motion does from one frame to the next.
[[nodiscard]] bool lightsGlide(std::span<const LightDesc> before, std::span<const LightDesc> now);
/// Hash of a frame's lightKey()s and its environment.
[[nodiscard]] std::uint64_t lightingKey(std::span<const std::uint64_t> lightKeys,
                                        const EnvironmentDesc& environment);

/// The rows that map a camera-relative point to [-1, 1]^3 in the unit cube scaled by `box` around
/// `center`: per local axis, the axis over its half extent and the offset (scene.cpp).
[[nodiscard]] std::array<gpu::Float4, 3> boxRows(const Placement& box, const Vec3& center);

/// Layout of `mesh`'s buffer with or without the fine page (meshes.cpp).
[[nodiscard]] MeshPlacement placeMesh(const MeshResource& mesh, bool fine);
/// Points the mesh record and BLAS inputs at `mesh.buffer`, laid out as `at` (meshes.cpp).
void bindMesh(const rhi::Device& device, MeshResource& mesh, const MeshPlacement& at, bool fine);

/// Bindless storage slot of a graph texture.
[[nodiscard]] inline std::uint32_t storageSlot(const rg::PassContext& context, rg::TextureId id) {
    return context.device().storageIndex(context.texture(id));
}

} // namespace kagami::renderer
