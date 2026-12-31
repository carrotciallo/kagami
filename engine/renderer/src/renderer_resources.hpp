// SPDX-License-Identifier: Apache-2.0
#pragma once

// GPU resources and per-frame-slot buffers of kagami::renderer::Renderer::Impl
// (renderer_impl.hpp), shared by its translation units.

#include <kagami/render_graph/render_graph.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kagami::renderer {

/// Lifetime of one BLAS LOD of a mesh (docs/geometry.md §5.2).
enum class BlasState : std::uint8_t {
    Absent,     ///< Not created: LOD1+ until the TLAS residency first wants it.
    Pending,    ///< Created; the next submitted frame builds it.
    Built,      ///< Built and readable by the TLAS build.
    Compacting, ///< `handle` is the compacted copy that this frame's compact_blas fills.
};

struct BlasLevel {
    rhi::AccelerationStructureHandle handle;
    rhi::BlasTriangles triangles;
    float error = 0.0F; ///< Absolute object-space error (MeshRecord::blasErrors).
    BlasState state = BlasState::Absent;
    std::uint32_t graphIndex = 0; ///< This frame's Renderer::Impl::scratchBlas entry.
    /// TLAS residency (residency.cpp, docs/geometry.md §5.2). Storage: of the build, or once
    /// known of the compacted copy.
    std::uint64_t bytes = 0;
    std::uint64_t buildBytes = 0; ///< `bytes` until compacted.
    /// Largest angular size of the instances that wanted this LOD since the last fit; 0: none did.
    float need = 0.0F;
    float priority = 0.0F; ///< The last need, decaying from then on.
    bool fit = false;      ///< This frame's fit (updateBlasResidency).
};

/// How a mesh's BLAS LOD is created and sized; views `level`.
[[nodiscard]] inline rhi::BlasDesc blasDesc(const BlasLevel& level, std::string_view name) {
    return {.geometries = std::span(&level.triangles, 1),
            .flags = rhi::AccelerationStructureFlags::PreferFastTrace |
                     rhi::AccelerationStructureFlags::AllowCompaction,
            .debugName = name};
}

/// Object -> world relative to `origin`, rotation * scale then translation.
[[nodiscard]] gpu::Float3x4 objectToWorld(const Placement& p, const Vec3d& origin);

inline constexpr std::uint32_t kNoIndex = 0xFFFFFFFFU;

/// The area of the bounding boxes of a mesh's large triangles in frames turned about +Y by i / 16
/// of 90 degrees: from the smallest on, rays test the fewest boxes in vain.
using BoxAreas = std::array<float, 16>;

// Where an instance's material sends it: its VisBuffer bucket, whether the real-time path draws it
// in the translucent pass instead (§9), and its TLAS mask and flags (docs/rendering.md §8.2, §8.3).
// Cutout instances run the alpha test in every ray query; the rest are forced opaque.
struct InstanceRouting {
    std::size_t bucket = 0;
    bool translucent = false;
    bool doubleSided = false;
    std::uint32_t tlasMask = gpu::kTlasMaskOpaque;
    std::uint32_t tlasFlags = rhi::kInstanceForceOpaque;
};

/// Meshes that never move, in one BLAS (static_batches.cpp, docs/geometry.md §5.3).
struct StaticBatch {
    struct Member {
        MeshId mesh;
        Placement placement;
        bool opaque = true; ///< Without an alpha cut-out.
    };
    std::vector<Member> members; ///< Geometry i of the BLAS. Empty: a free slot.
    /// This frame's instance of each member and how many are there; the BLAS needs all.
    std::vector<std::uint32_t> found;
    std::size_t foundCount = 0;
    Vec3d origin;
    Quat turn; ///< From the frame of the BLAS, which follows the walls, to the world.
    std::uint64_t triangles = 0;
    BlasLevel level;
    std::vector<rhi::BlasTriangles> geometries; ///< Until built.
    rhi::BufferHandle transforms;               ///< gpu::Float3x4 per member, until built.
    bool failed = false;                        ///< Did not fit: its members stay on their own.
};

struct StaticBatches {
    struct Ref {
        std::uint32_t batch = 0;
        std::uint32_t member = 0;
    };
    /// A stationary instance of this frame outside of any batch.
    struct Loose {
        std::uint64_t key = 0;
        StaticBatch::Member member;
        Vec3d center;
        std::uint64_t triangles = 0;
        BoxAreas boxes{}; ///< MeshResource::boxes in the world.
    };
    std::vector<StaticBatch> batches;
    /// By entity << 32 | the part of it.
    std::unordered_map<std::uint64_t, Ref> members;
    std::unordered_set<std::uint64_t> restless; ///< Moved although stationary: never batched again.
    std::vector<Loose> loose;
    std::vector<std::uint32_t> alone; ///< This frame's members of batches that cannot be traced.
    std::uint64_t looseHash = 0;
    std::uint32_t settled = 0; ///< Frames without a change of `loose`.
};

struct MeshEmitterWeights {
    std::vector<gpu::AliasEntry> entries;
    double area = 0.0;
    std::array<double, 6> moment{};
};

/// Sections of a mesh buffer, in layout order.
enum class MeshSection : std::uint8_t {
    Vertices,
    Indices, ///< The LOD0 list.
    Meshlets,
    MeshletVertices,
    MeshletTriangles,
    ClusterLods,
    LodLevels,
    BlasLod1,
    BlasLod2,
    BlasLod3,
    CoarseClusterLods, ///< ClusterLods and LodLevels while only the coarse page is resident.
    CoarseLodLevels,
};
inline constexpr std::size_t kMeshSections = 12;

/// Where each section starts in a mesh buffer, and the buffer's size.
struct MeshPlacement {
    std::array<std::uint64_t, kMeshSections> offsets{};
    std::uint64_t size = 0;
    [[nodiscard]] std::uint64_t at(MeshSection s) const {
        return offsets.at(static_cast<std::size_t>(s));
    }
};

/// BLAS LOD0 and LOD1 live in the fine page (docs/geometry.md §3.3).
inline constexpr std::uint32_t kFineBlasLods = 2;

/// TLAS residency of one instance (docs/geometry.md §5.1), kept while the instance at its index
/// keeps its entity and mesh.
struct RtTier {
    std::uint64_t key = ~std::uint64_t{0}; ///< entity << 32 | mesh index; none is the default.
    std::uint32_t lod = 0;
    bool resident = true;
    std::uint32_t held = 0; ///< Frames since the tier last changed.
};

/// Streaming state of a mesh with a fine page (mesh_streaming.cpp, docs/geometry.md §6.2).
struct MeshPaging {
    bool resident = false;         ///< The mesh buffer holds the fine page.
    std::uint64_t pageBytes = 0;   ///< The fine page.
    std::uint64_t coarseBytes = 0; ///< Mesh buffer sizes without and with the fine page.
    std::uint64_t fullBytes = 0;
    /// The most a fine cluster's parent error reaches: below the threshold, no cut needs one.
    float maxFineParentError = 0.0F;
    float fineRadius = 0.0F; ///< Around the bounds center: every fine cluster's parent sphere.
    std::uint32_t coarseLevel0 = 0; ///< MeshRecord::level0Meshlets without the fine page.
    /// Largest angular size of the instances that needed the page since the last fit; 0: none did.
    float need = 0.0F;
    std::uint64_t neededAt = 0; ///< Last device frame + 1 with a need; 0: never.
    bool want = false;          ///< This frame's fit (updateMeshStreaming).
    bool fit = false;
    rhi::BufferHandle staged;   ///< Filled, or being filled (`reading`), until the page uploads.
    std::uint32_t reading = 0;  ///< 1 between stagingFor() and commitResidency().
    bool uploadPending = false; ///< The mesh buffer is a target of Impl::pendingBuffers.
};

/// A BLAS of one skinned instance in one frame slot (skinning.cpp, docs/animation.md §4.4).
struct PosedBlas {
    rhi::AccelerationStructureHandle handle;
    bool built = false;
    std::uint32_t refits = 0; ///< Since the last build.
};

/// What a skinned mesh adds (skinning.cpp). Its MeshResource::buffer has no vertices: shaders read
/// those that the skin pass writes.
struct SkinResource {
    /// Bind-pose vertices, influences and the LOD0 list; owned by the async compute queue.
    rhi::BufferHandle buffer;
    std::uint64_t influencesAt = 0; ///< Byte offsets in it.
    std::uint64_t indicesAt = 0;
    std::uint32_t vertexCount = 0;
    bool uploadPending = true; ///< `buffer` is a target of Impl::pendingBuffers.
    rg::BufferId graphId;      ///< This frame's, when it is used or uploaded.
    /// Bind-pose box around the vertices that each joint moves; lo > hi for a joint without any.
    struct JointBox {
        Vec3 lo;
        Vec3 hi;
    };
    std::vector<JointBox> joints;
    /// Per frame slot, by the order of the mesh's instances in the frame. They share a topology, so
    /// any of the structures can be refit to any instance.
    std::array<std::vector<PosedBlas>, rhi::kFramesInFlight> blas;
    std::uint32_t posed = 0; ///< Instances of this frame.
};

/// One skinned instance of the frame being declared.
struct PosedInstance {
    MeshId mesh;
    std::uint32_t blas = 0; ///< SkinResource::blas entry in the frame's slot.
    std::uint32_t pose = 0;
    std::uint32_t record = 0;      ///< Its MeshRecord in Renderer::Impl::scratchMeshes.
    std::uint32_t firstVertex = 0; ///< In the slot's PosedVertices.
    gpu::DeviceAddress palette = 0;
    gpu::DeviceAddress previousPalette = 0;
    bool rebuild = false; ///< Else a refit.
    rg::AccelerationStructureId graphId;
};

/// Per frame slot: what the skin pass reads and writes, for all skinned instances of a frame.
struct PosedVertices {
    rhi::BufferHandle palettes; ///< Host-written: the current, then the previous one of each pose.
    std::uint64_t palettesCapacity = 0;
    /// gpu::MeshVertex[vertexCount], then the previous positions.
    rhi::BufferHandle vertices;
    std::uint64_t verticesCapacity = 0;
    /// The BLAS input: a copy of the positions that never leaves the async compute queue.
    rhi::BufferHandle positions;
    std::uint64_t positionsCapacity = 0;
};

/// A mesh: one device buffer holding vertices, indices, meshlet data and BLAS LOD index lists
/// (MeshSection), plus a BLAS per LOD.
struct MeshResource {
    rhi::BufferHandle buffer;
    std::array<BlasLevel, gpu::kBlasLods> blas;
    std::uint32_t blasLodCount = 1;
    gpu::MeshRecord record{};
    /// Bytes of each section: always resident, and only with the fine page (after the former).
    struct SectionBytes {
        std::uint64_t coarse = 0;
        std::uint64_t fine = 0;
    };
    std::array<SectionBytes, kMeshSections> sections{};
    std::optional<MeshPaging> paging; ///< Meshes added with MeshData::finePage.
    std::optional<SkinResource> skin; ///< Meshes added with MeshData::influences: no own BLAS.
    std::uint32_t level0Meshlets = 0; ///< Of the whole mesh.
    std::uint32_t meshletCount = 0;
    std::uint32_t triangleCount = 0;
    Vec3 boundsCenter; ///< Object-space AABB center: the back-to-front key of translucents.
    BoxAreas boxes{};  ///< 0 without a CPU copy of the triangles.
    std::string name;
    /// The finest BLAS LOD whose triangles are resident.
    [[nodiscard]] std::uint32_t finestBlas() const noexcept {
        return paging && !paging->resident ? kFineBlasLods : 0;
    }
    /// The BLAS LOD that always exists; the others come and go with the AccelerationStructures
    /// budget.
    [[nodiscard]] std::uint32_t baseBlas() const noexcept { return paging ? kFineBlasLods : 0; }
    /// Object-space positions and triangle list, kept for emissive-triangle power (emitters.cpp);
    /// Empty for streamed or opted-out meshes, and after weights are computed.
    std::optional<MeshEmitterWeights> emitterWeights;
    std::vector<Vec3> positions;
    std::vector<std::uint32_t> indices;
};

/// Light selection tables (emitters.cpp), cached across frames while the emitter set is stable.
struct EmitterTable {
    std::vector<gpu::AliasEntry> entries;     ///< lights, then `instances`.
    std::vector<gpu::AliasEntry> meshEntries; ///< The tables of `meshRoster`'s meshes.
    std::vector<MeshId> meshRoster;
    rhi::BufferHandle meshTable;
    bool meshTableDirty = false;
    std::vector<gpu::EmissiveInstance> instances;
    double power = 0.0;        ///< Total power of the finite emitters.
    double powerChange = 0.0;  ///< Since the previous frame.
    bool powerChanged = false; ///< By more than rounding.
    /// The share of the power that is in lights that changed, came or went.
    double changedShare = 0.0;
    bool powerSwitched = false; ///< Far more than in the frame before: a lamp went on or off.
    /// How many equal lights and emissive instances would spread the power as evenly.
    double effectiveCount = 0.0;
    /// The emitters in table order, without their instance indices, orientations and scales: light
    /// ids, and so ReSTIR DI reservoirs, stay valid while it does not change.
    std::uint64_t key = 0;
    std::vector<float> areas;   ///< World area behind the weight of each of `instances`.
    std::uint64_t rebuilds = 0; ///< Incremented by every rebuild.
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

    platform::Extent extent;
    /// 3D, ping-pong: albedo times the in-scattered radiance towards the camera (exposed; alpha:
    /// history frames); source[parity] is the newest.
    std::array<rhi::TextureHandle, 2> source;
    /// 3D, ping-pong with `source`: the luminance bands 0 and 1 of albedo times the NEE light.
    std::array<rhi::TextureHandle, 2> direction;
    /// 3D Rgba16Float, ping-pong with `source`: the luminance bands 0 and 1 of albedo times the
    /// indirect and multiply scattered light.
    std::array<rhi::TextureHandle, 2> indirect;
    /// 3D, ping-pong with `source`: `source` without the light of the shaft maps.
    std::array<rhi::TextureHandle, 2> soft;
    rhi::TextureHandle scattering; ///< 3D: integrated in-scattering (exposed) and transmittance.
    std::array<bool, 2> sourceWritten{};
    bool scatteringWritten = false;
    std::uint32_t parity = 0;
    bool historyValid = false;      ///< source[parity] holds the previous frame's fog.
    bool active = false;            ///< This frame runs fog_inject and fog_integrate.
    gpu::Float2 range{};            ///< FrameConstants::fogRange of this frame.
    std::uint32_t shaftSuns = 0;    ///< Directional lights with a shaft map this frame.
    std::uint32_t shaftMirrors = 0; ///< Mirror lights with one.
    gpu::Float2 previousRange{};    ///< The range that source[parity] was made with.
};

/// Levels of the largest image (16384 x 16384).
inline constexpr std::uint32_t kMaxImageMips = 15;

struct ImageResource {
    rhi::TextureHandle texture;
    std::uint32_t sampled = 0;
    /// Texture streaming (docs/geometry.md §6.3). `texture` holds levels [top, mipLevels) of the
    /// full chain; levels at and below `tail` stay resident. A fixed image has tail == top == 0.
    std::uint32_t top = 0;
    std::uint32_t tail = 0;
    std::uint32_t mipLevels = 1;
    std::uint32_t width = 0; ///< Full extent.
    std::uint32_t height = 0;
    rhi::Format format = rhi::Format::Undefined;
    std::string name;
    /// Allocation size with `top` at each level (TextureDesc memory requirements).
    std::array<std::uint64_t, kMaxImageMips> bytesAtTop{};
    /// Last device frame whose feedback asked for each level as the finest.
    std::array<std::uint64_t, kMaxImageMips> asked{};
    /// Feedback frames that named the image, decayed by 7/8 per frame: the priority.
    float hits = 0.0F;
    /// Per level: the staging buffer a read fills (`reading`) or filled, until a promotion
    /// uploads it.
    std::array<rhi::BufferHandle, kMaxImageMips> staged{};
    std::uint32_t reading = 0;  ///< Bit per level.
    bool uploadPending = false; ///< `texture` is a target of Impl::pendingImages.
    std::uint32_t want = 0;     ///< This frame's wanted top level (updateStreaming).
    std::uint32_t fit = 0;      ///< This frame's top level within the budget.
    [[nodiscard]] bool streamed() const noexcept { return tail != 0; }
};

/// Tightly packed bytes of one full-chain level.
[[nodiscard]] inline std::uint64_t levelBytes(const ImageResource& image, std::uint32_t level) {
    const std::uint64_t block = rhi::blockExtent(image.format);
    const std::uint64_t columns = (std::max(image.width >> level, 1U) + block - 1) / block;
    const std::uint64_t rows = (std::max(image.height >> level, 1U) + block - 1) / block;
    return columns * rows * rhi::bytesPerTexel(image.format);
}

/// SkinResource::buffer between frames.
inline constexpr rg::ResourceState kSkinSource{.access = rg::Access::StorageRead,
                                               .stages = rg::ShaderStages::Compute,
                                               .queue = rhi::QueueType::AsyncCompute};

/// A buffer waiting for the next frame's upload pass.
struct PendingBuffer {
    enum class Kind : std::uint8_t {
        Mesh, ///< MeshResource::buffer: also a BLAS build input.
        Skin, ///< SkinResource::buffer: goes to the async compute queue.
        EmitterTable,
    };
    struct Region {
        rhi::BufferHandle from; ///< `staging` or `source`.
        std::uint64_t offset = 0;
        std::uint64_t targetOffset = 0;
        std::uint64_t size = 0;
    };
    rhi::BufferHandle staging; ///< Host data; invalid when every region comes from `source`.
    rhi::BufferHandle target;
    /// The mesh buffer `target` replaces (docs/geometry.md §6.2), destroyed after the copy.
    rhi::BufferHandle source;
    std::vector<Region> regions;
    MeshId mesh; ///< Of a mesh or skin buffer; invalid otherwise.
    Kind kind = Kind::Mesh;
    bool copied = false; ///< flushUploads() ran the copies; publish remains. Not for skins.
};

struct PendingImage {
    ImageId image;
    rhi::TextureHandle target;
    struct Upload {
        rhi::BufferHandle staging;
        std::uint64_t offset = 0;
        std::uint32_t mip = 0; ///< Of `target`.
    };
    std::vector<Upload> uploads;
    std::vector<rhi::BufferHandle> stagings; ///< Owned; released after the upload.
    /// A streaming resize (docs/geometry.md §6.3): `keptMips` levels copied from the image that
    /// `target` replaces, from `sourceMip` into `targetMip` onwards. Destroyed after the upload.
    rhi::TextureHandle source;
    std::uint32_t sourceMip = 0;
    std::uint32_t targetMip = 0;
    std::uint32_t keptMips = 0;
};

/// A TSNC neural texture set queued for GPU decode + mip generation on the next frame (tsnc.cpp).
struct PendingNeuralSet {
    struct MapTarget {
        ImageId image;
        rhi::TextureHandle texture;
        std::uint32_t channelOffset = 0;
        std::uint32_t channelCount = 0;
        std::uint32_t flags = 0;
        std::uint32_t mipLevels = 1;
        std::array<std::uint32_t, kMaxImageMips> mipTexelOffsets{};
        rg::TextureId graphId; ///< Set during declareNeuralDecodes().
    };
    struct LatentPlane {
        rhi::TextureHandle texture;
        std::uint64_t stagingOffset = 0;
        rg::TextureId graphId; ///< Set during declareNeuralDecodes().
    };
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t mipLevels = 1;
    std::uint64_t totalScratchBytes = 0;
    rhi::BufferHandle staging; ///< BC1 latent planes followed by FP16 MLP weights.
    rhi::BufferHandle weights; ///< Device-local FP16 weights copy.
    std::uint64_t weightsStagingOffset = 0;
    rg::BufferId stagingGraphId;
    rg::BufferId weightsGraphId;
    rg::BufferId scratchGraphId;
    std::vector<LatentPlane> latents;
    std::vector<MapTarget> maps;
};

/// A streamed part stays resident until nothing needed it for this many frames.
inline constexpr std::uint64_t kStreamingHoldFrames = 120;

/// What the streamed resources of `category`, now `streamedBytes`, may use (docs/geometry.md
/// §6.1): the budget less the headroom and what else the category holds. Retiring bytes will be
/// free: counting them would evict further parts for a few frames, which retire in turn.
[[nodiscard]] std::uint64_t streamingRoom(const rhi::Device& device, rhi::MemoryCategory category,
                                          std::uint64_t streamedBytes);

/// Whether a replacement of `bytes` fits beside everything in use, retiring resources included.
[[nodiscard]] bool replacementFits(const rhi::Device& device, rhi::MemoryCategory category,
                                   std::uint64_t bytes);

/// Streaming state of the renderer (streaming.cpp, mesh_streaming.cpp, docs/geometry.md §6).
struct ResidencyState {
    /// Mesh pages, then texture levels, each most urgent first.
    std::vector<ResidencyRequest> requests;
    std::uint32_t reads = 0;          ///< Between stagingFor and commitResidency.
    std::uint64_t frameStaging = 0;   ///< Bytes handed out since the last frame.
    std::uint32_t streamedImages = 0; ///< Feedback runs while any exist.
    /// Reads of removed meshes and images, released when committed.
    std::vector<std::pair<ResidencyRequest, rhi::BufferHandle>> orphans;
    /// Per frame slot: the host copy of texture_feedback, and whether this slot's frame wrote it.
    std::array<rhi::BufferHandle, rhi::kFramesInFlight> feedback{};
    std::array<bool, rhi::kFramesInFlight> feedbackWritten{};
    /// By sampled slot: the image and its `top` when the slot was assigned, so that feedback
    /// frames later maps to full-chain levels.
    struct SlotOwner {
        ImageId image;
        std::uint32_t top = 0;
    };
    std::vector<SlotOwner> slotOwners;
    GpuStats::Residency textures;
    GpuStats::Residency geometry;
    GpuStats::Residency accelerationStructures;
    /// What the fit left of the AccelerationStructures budget, for LODs first wanted this frame.
    std::uint64_t blasRoom = 0;
    /// A BLAS LOD the fit may keep or create (residency.cpp).
    struct BlasItem {
        MeshId mesh;
        std::uint32_t lod = 0;
        float priority = 0.0F;
    };
    /// A fine page the fit may keep or load (mesh_streaming.cpp).
    struct PageItem {
        MeshId mesh;
        float priority = 0.0F;
        std::uint64_t bytes = 0;
    };
    /// One level the fit may add to an image, or a level to request (streaming.cpp).
    struct FitItem {
        ImageId image;
        std::uint32_t level = 0;
        std::uint32_t rank = 0; ///< Levels above the wanted one.
        float priority = 0.0F;
        std::uint64_t bytes = 0;
    };
};

/// Persistent texture with the graph state of its last use.
struct HistoryTexture {
    rhi::TextureHandle texture;
    bool written = false;
};

/// The vendor's library that runs `upscaler`, if one does.
[[nodiscard]] constexpr std::optional<rhi::VendorUpscaler> vendorOf(Upscaler upscaler) noexcept {
    switch (upscaler) {
    case Upscaler::Taau:
    case Upscaler::Fsr3:
        return std::nullopt;
    case Upscaler::Dlss:
        return rhi::VendorUpscaler::Dlss;
    case Upscaler::DlssRr:
        return rhi::VendorUpscaler::DlssRayReconstruction;
    case Upscaler::Fsr4:
        return rhi::VendorUpscaler::Fsr4;
    case Upscaler::Xess:
        return rhi::VendorUpscaler::Xess;
    case Upscaler::Oidn:
        return rhi::VendorUpscaler::Oidn;
    }
    return std::nullopt; // Unreachable: GCC warns without a return after an exhaustive switch.
}

/// Persistent FSR 3.1 textures (docs/rendering.md §7.4), one set per ping-pong parity.
inline constexpr std::size_t kFsr3Luma = 0;         ///< R16Float, pre-exposed.
inline constexpr std::size_t kFsr3Accumulation = 1; ///< R8Unorm.
inline constexpr std::size_t kFsr3LumaHistory = 2;  ///< Rgba16Float: the last four frames.
inline constexpr std::size_t kFsr3TextureCount = 3;

/// Persistent denoiser textures (docs/rendering.md §6.2), one set per ping-pong parity.
/// The slow histories, Rgba16Float: rgb, history length. Diffuse, specular and direct.
inline constexpr std::size_t kDnSlow = 0;
/// Rgba16Float: diffuse (luminance, hit distance), specular (luminance, hit distance).
inline constexpr std::size_t kDnFast = 3;
inline constexpr std::size_t kDnMoments = 4; ///< Rgba16Float: diffuse and specular (m1, deviation).
inline constexpr std::size_t kDnDirect = 5;  ///< Rgba16Float: direct (luminance, 0, m1, deviation).
/// Rgba16Float, one texel per 8x8 pixels: how the diffuse light changes (DenoiseTemporalParams).
inline constexpr std::size_t kDnChange = 6;
/// Rgba16Float: SignalSlots::direction; a single texel where the frame has no lighting grid.
inline constexpr std::size_t kDnDirection = 7;
inline constexpr std::size_t kDnGuide = 8;   ///< R32Uint: instance id.
inline constexpr std::size_t kDnDynamic = 9; ///< R8Unorm: dynamic-lighting age.
inline constexpr std::size_t kDenoiserTextureCount = 10;
/// Frames after a reset of the denoiser in which it and the GI rays do extra work (§6.2).
inline constexpr std::uint32_t kDenoiserWarmFrames = 64;
/// FitMemory's render scales are sixteenths; this one is native resolution.
inline constexpr std::uint32_t kNativeFitSteps = 16;

/// VisBuffer draw buckets (docs/rendering.md §8.1, §8.2): pipeline x cull mode. Bucket index is
/// masked * 2 + doubleSided; the frame issues one drawMeshTasks per non-empty bucket.
inline constexpr std::size_t kVisBuckets = 4;
[[nodiscard]] constexpr std::size_t visBucket(bool masked, bool doubleSided) noexcept {
    return (masked ? 2U : 0U) + (doubleSided ? 1U : 0U);
}

/// One indirect VisBuffer draw: a chunk of a bucket's instances whose task items stay within
/// rhi::kMaxMeshTaskGroupsX (#216: VK_EXT_mesh_shader guarantees no more groups per draw).
struct VisDraw {
    std::size_t bucket = 0;
    std::uint32_t taskBase = 0;
};

/// One instance of the translucent pass (docs/rendering.md §9): an indirect mesh draw through its
/// own DrawSlot over its own range of FrameConstants::tasks, issued back to front.
struct TranslucentDraw {
    std::uint32_t instance = 0;
    std::uint32_t meshletCount = 0;
    std::uint32_t taskBase = 0;
    std::uint32_t slot = 0; ///< DrawSlot index: visDraws + position in back-to-front order.
    bool doubleSided = false;
    bool blend = false;     ///< Alpha-blended: drawn forward; otherwise it refracts (prepass).
    float distance2 = 0.0F; ///< Squared camera distance of the bounds center.
};

struct HistoryBuffer {
    rhi::BufferHandle buffer;
    bool written = false;
};

/// The mirror lights of the previous frame (mirror_lights.cpp), relative to its camera at `origin`.
struct MirrorHistory {
    std::vector<gpu::MirrorRecord> mirrors;
    std::vector<gpu::MirrorLight> lights;
    Vec3d origin;
};

/// Host-visible per-frame-slot buffers (Charter §6.1: one set per frame in flight).
struct FrameSlot {
    rhi::BufferHandle scene; ///< FrameConstants, records, cull items, TLAS instances.
    std::uint64_t sceneCapacity = 0;
    /// Host-written alias table and emissive triangles. Rewritten only when the slot holds an
    /// older rebuild than EmitterTable::rebuilds: it can reach a gigabyte.
    rhi::BufferHandle emitters;
    std::uint64_t emittersCapacity = 0;
    std::uint64_t emittersRebuild = 0;
    rhi::AccelerationStructureHandle tlas;
    /// Built from the transmissive tail of the instances (docs/rendering.md §8.3).
    rhi::AccelerationStructureHandle tlasTransmissive;
    rhi::BufferHandle instanceStaging; ///< Host-written TLAS instances.
    rhi::BufferHandle instanceBuffer;  ///< Device copy built from (logical transfer queue).
    std::uint32_t tlasCapacity = 0;
    /// Device-local, written by instance_cull: DrawSlot[] (indirect arguments) and TaskItem[].
    rhi::BufferHandle drawSlots;
    std::uint64_t drawSlotsCapacity = 0;
    rhi::BufferHandle tasks;
    std::uint64_t tasksCapacity = 0;
    /// Host-visible copy of the frame's drawn VisBuffer meshlet count (GpuStats::drawnMeshlets).
    rhi::BufferHandle cullStats;
    bool cullStatsWritten = false;
    rhi::BufferHandle readback; ///< Radiance, display, motion, visibility, depth, pick.
    std::uint64_t readbackCapacity = 0;
    PosedVertices posed;
};

/// A VisBuffer instance's visibility words (docs/geometry.md §4.2): `base` holds the instance
/// bit, the next `words - 1` one bit per meshlet.
struct VisibilityRange {
    std::uint32_t base = 0;
    std::uint32_t words = 0;
};

/// Two-phase occlusion culling state that persists across frames (occlusion.cpp).
struct OcclusionState {
    rhi::BufferHandle visibility; ///< Device-local words, zero-filled when (re)created.
    std::uint32_t capacity = 0;   ///< Words.
    /// A frame zero-filled it after (re)creation; frames export it for a compute read.
    bool cleared = false;
    /// The frame being declared runs both phases (FrameDesc::occlusionCulling and VisBuffer
    /// draws); otherwise one frustum-culled pass.
    bool active = false;
    /// Ranges keyed by entity << 32 | occurrence, where occurrence counts the entity's
    /// preceding adjacent instances. A range never moves; freed ones are reclaimed by
    /// compaction, which starts a fresh table (the words are then cleared).
    std::unordered_map<std::uint64_t, VisibilityRange> ranges;
    std::uint32_t end = 0;                  ///< Bump allocation end, words.
    std::uint32_t frameWords = 0;           ///< Words of the current frame's instances.
    std::uint32_t drawnMeshlets = 0;        ///< GpuStats::drawnMeshlets.
    std::vector<std::uint32_t> occurrences; ///< Per frame instance (assignVisibility scratch).
};

/// Byte offsets inside FrameSlot::scene for the frame being declared.
struct SceneLayout {
    std::uint64_t instances = 0;
    std::uint64_t meshes = 0;
    std::uint64_t materials = 0;
    std::uint64_t materialExtensions = 0;
    std::uint64_t lights = 0;
    std::uint64_t cullItems = 0; ///< CullItem[cullItemCount]
    std::uint64_t drawSlots =
        0; ///< DrawSlot[drawSlotCount] at zero groups, for FrameSlot::drawSlots.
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
    std::uint64_t probe = 0;
    std::uint64_t accumulated = 0;
    std::uint64_t size = 0;
};

} // namespace kagami::renderer
