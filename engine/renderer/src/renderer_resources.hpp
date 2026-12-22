// SPDX-License-Identifier: Apache-2.0
#pragma once

// GPU resources and per-frame-slot buffers of kagami::renderer::Renderer::Impl
// (renderer_impl.hpp), shared by its translation units.

#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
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
};

struct MeshEmitterWeights {
    std::vector<gpu::AliasEntry> entries;
    double area = 0.0;
    std::array<double, 6> moment{};
};

/// A mesh: one device buffer holding vertices, indices, meshlet data and BLAS LOD index lists,
/// plus a BLAS per LOD.
struct MeshResource {
    rhi::BufferHandle buffer;
    std::array<BlasLevel, gpu::kBlasLods> blas;
    std::uint32_t blasLodCount = 1;
    gpu::MeshRecord record{};
    std::uint32_t meshletCount = 0;
    std::uint32_t triangleCount = 0;
    Vec3 boundsCenter; ///< Object-space AABB center: the back-to-front key of translucents.
    std::string name;
    /// Object-space positions and triangle list, kept for emissive-triangle power (emitters.cpp).
    std::optional<MeshEmitterWeights> emitterWeights;
    std::vector<Vec3> positions;
    std::vector<std::uint32_t> indices;
};

/// Light selection tables (emitters.cpp), cached across frames while the emitter set is stable.
struct EmitterTable {
    std::vector<gpu::AliasEntry> entries;     ///< lights, then emissive triangles or instances.
    std::vector<gpu::AliasEntry> meshEntries; ///< Shared per-mesh triangles in two-level mode.
    std::vector<MeshId> meshRoster;
    rhi::BufferHandle meshTable;
    bool meshTableDirty = false;
    bool twoLevel = false;
    std::vector<gpu::EmissiveTriangle> triangles;
    double power = 0.0; ///< Total power of the finite emitters.
    /// How many equal lights and emissive instances would spread the power as evenly.
    double effectiveCount = 0.0;
    /// The emitters in table order, without their orientations and scales: light ids, and so
    /// ReSTIR DI reservoirs, stay valid while it does not change.
    std::uint64_t key = 0;
    std::uint64_t basisKey = 0; ///< Orientations and scales of the emissive instances.
    std::uint64_t rebuilds = 0; ///< Incremented by every rebuild.
    bool valid = false;
    std::vector<std::byte> keyScratch;
    std::vector<std::byte> basisScratch;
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

/// Host data waiting for the next frame's upload pass.
struct PendingBuffer {
    rhi::BufferHandle staging; ///< Invalid once flushUploads() copied it; publish remains.
    rhi::BufferHandle target;
    std::uint64_t size = 0;
    bool blasInput = true;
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

/// Texture streaming state of the renderer (streaming.cpp, docs/geometry.md §6.3).
struct TextureStreaming {
    std::vector<ResidencyRequest> requests;
    std::uint32_t reads = 0;          ///< Between stagingFor and commitResidency.
    std::uint64_t frameStaging = 0;   ///< Bytes handed out since the last frame.
    std::uint32_t streamedImages = 0; ///< Feedback runs while any exist.
    /// Reads of removed images, released when committed.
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
    /// Images that resizes replaced, still charged to the category: the frame that replaced each,
    /// and its bytes.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> retiring;
    GpuStats::TextureResidency stats;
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

/// Persistent denoiser textures (docs/rendering.md §6.2), one set per ping-pong parity.
/// The slow histories, Rgba16Float: rgb, history length. Diffuse, specular and direct.
inline constexpr std::size_t kDnSlow = 0;
/// Rgba16Float: diffuse (luminance, hit distance), specular (luminance, hit distance).
inline constexpr std::size_t kDnFast = 3;
inline constexpr std::size_t kDnMoments = 4; ///< Rgba16Float: diffuse and specular (m1, deviation).
inline constexpr std::size_t kDnDirect = 5;  ///< Rgba16Float: direct (luminance, 0, m1, deviation).
inline constexpr std::size_t kDnGuide = 6;   ///< R32Uint: instance id.
inline constexpr std::size_t kDnDynamic = 7; ///< R8Unorm: dynamic-lighting age.
inline constexpr std::size_t kDenoiserTextureCount = 8;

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
    std::uint64_t accumulated = 0;
    std::uint64_t size = 0;
};

} // namespace kagami::renderer
