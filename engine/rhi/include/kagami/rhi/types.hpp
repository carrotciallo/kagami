// SPDX-License-Identifier: Apache-2.0
#pragma once

// RHI value types (Charter §7): generational handles, enums and POD descriptors. Nothing here
// names a Vulkan type; the Vulkan backend translates these in engine/rhi/src/.

#include <kagami/core/color.hpp>
#include <kagami/core/handle.hpp>
#include <kagami/shader_lib/types.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

namespace kagami::rhi {

// --- Bit-flag enums -----------------------------------------------------------------------------

template <typename E>
struct EnableBitmask : std::false_type {};

template <typename E>
concept BitmaskEnum = std::is_enum_v<E> && EnableBitmask<E>::value;

template <BitmaskEnum E>
[[nodiscard]] constexpr E operator|(E lhs, E rhs) noexcept {
    using U = std::underlying_type_t<E>;
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): flag combinations.
    return static_cast<E>(static_cast<U>(lhs) | static_cast<U>(rhs));
}

template <BitmaskEnum E>
[[nodiscard]] constexpr E operator&(E lhs, E rhs) noexcept {
    using U = std::underlying_type_t<E>;
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): flag combinations.
    return static_cast<E>(static_cast<U>(lhs) & static_cast<U>(rhs));
}

template <BitmaskEnum E>
constexpr E& operator|=(E& lhs, E rhs) noexcept {
    lhs = lhs | rhs;
    return lhs;
}

/// True when any bit of `bits` is set in `value`.
template <BitmaskEnum E>
[[nodiscard]] constexpr bool hasAny(E value, E bits) noexcept {
    return static_cast<std::underlying_type_t<E>>(value & bits) != 0;
}

// --- Handles ------------------------------------------------------------------------------------

struct BufferTag;
struct TextureTag;
struct SamplerTag;
struct PipelineTag;
struct AccelerationStructureTag;
struct SwapchainTag;
struct MemoryBlockTag;

using BufferHandle = Handle<BufferTag>;
using TextureHandle = Handle<TextureTag>;
using SamplerHandle = Handle<SamplerTag>;
using PipelineHandle = Handle<PipelineTag>;
using AccelerationStructureHandle = Handle<AccelerationStructureTag>;
using SwapchainHandle = Handle<SwapchainTag>;
using MemoryBlockHandle = Handle<MemoryBlockTag>;

// --- Device-level enums -------------------------------------------------------------------------

/// Frames the CPU may record ahead of GPU completion (Charter §6.1).
inline constexpr std::uint32_t kFramesInFlight = 2;

/// X task-group count per drawMeshTasks() call: the VK_EXT_mesh_shader guaranteed minimum of
/// maxTaskWorkGroupCount[0]. Larger ranges split into several draws (#216).
inline constexpr std::uint32_t kMaxMeshTaskGroupsX = 65535;

/// Logical queues (Charter §7.2). Several logical queues may share one physical queue family.
enum class QueueType : std::uint8_t { Graphics, AsyncCompute, Transfer };
inline constexpr std::size_t kQueueTypeCount = 3;

[[nodiscard]] std::string_view toString(QueueType queue) noexcept;

/// Validation-layer configuration. Synchronization adds synchronization checks to Core Check;
/// GpuAssisted runs GPU-AV alone, as the layer recommends (Core Check is covered by the other
/// modes). AGENTS.md §4.3 requires the Synchronization and GpuAssisted passes, run separately,
/// for every GPU-facing change.
enum class ValidationMode : std::uint8_t { Off, Core, Synchronization, GpuAssisted };

[[nodiscard]] std::string_view toString(ValidationMode mode) noexcept;

/// Budget categories (Charter §7.4). Every allocation is charged to exactly one.
enum class MemoryCategory : std::uint8_t {
    Geometry,
    Textures,
    AccelerationStructures,
    TransientTargets,
    Staging,
};
inline constexpr std::size_t kMemoryCategoryCount = 5;

[[nodiscard]] std::string_view toString(MemoryCategory category) noexcept;

/// Default per-category budgets, sized for the 8 GB baseline (Charter §1).
inline constexpr std::array<std::uint64_t, kMemoryCategoryCount> kDefaultMemoryBudgets{
    std::uint64_t{1280} << 20U, // Geometry
    std::uint64_t{3072} << 20U, // Textures
    std::uint64_t{2048} << 20U, // AccelerationStructures
    std::uint64_t{1536} << 20U, // TransientTargets
    std::uint64_t{512} << 20U,  // Staging
};

/// The 12 GB memory tier (RFC 0002 §3.3): the baseline with 5.5 GiB of transient targets, enough
/// for native 4K internal resolution. Like the baseline it leaves 0.5 GiB of the card unbudgeted.
/// Applications opt in explicitly; the 8 GB baseline stays the default so that overruns show.
inline constexpr std::array<std::uint64_t, kMemoryCategoryCount> k12GbMemoryBudgets{
    std::uint64_t{1280} << 20U, // Geometry
    std::uint64_t{3072} << 20U, // Textures
    std::uint64_t{2048} << 20U, // AccelerationStructures
    std::uint64_t{5632} << 20U, // TransientTargets
    std::uint64_t{512} << 20U,  // Staging
};

/// When a destroyed resource goes.
enum class Retire : std::uint8_t {
    AfterSubmitted, ///< Once the GPU has done all work submitted so far.
    Now,            ///< At once: the caller knows that no submitted work uses it.
};

/// Where a buffer lives. Upload and Readback buffers are persistently mapped.
enum class MemoryLocation : std::uint8_t {
    Device,   ///< GPU-local; not mapped.
    Upload,   ///< Host-visible, written sequentially by the CPU.
    Readback, ///< Host-visible and cached, read by the CPU.
};

// --- Buffers ------------------------------------------------------------------------------------

/// Every buffer also gets a device address (Charter §7.3), so no flag exists for it.
enum class BufferUsage : std::uint8_t {
    None = 0,
    TransferSrc = 1U << 0U,
    TransferDst = 1U << 1U,
    Storage = 1U << 2U,
    Index = 1U << 3U,
    Indirect = 1U << 4U,
    /// Vertex/index/instance input to an acceleration-structure build.
    AccelerationStructureInput = 1U << 5U,
    /// Scratch memory for acceleration-structure builds (aligned accordingly).
    AccelerationStructureScratch = 1U << 6U,
};
template <>
struct EnableBitmask<BufferUsage> : std::true_type {};

struct BufferDesc {
    std::uint64_t size = 0;
    BufferUsage usage = BufferUsage::None;
    MemoryLocation location = MemoryLocation::Device;
    MemoryCategory category = MemoryCategory::Geometry;
    std::string_view debugName;
    /// Used by several queues at once, without ownership transfers.
    bool concurrent = false;
};

/// Size, alignment and compatible memory types of a resource placed in a memory block.
struct MemoryRequirements {
    std::uint64_t size = 0;
    std::uint64_t alignment = 1;
    std::uint32_t memoryTypeBits = 0; ///< Opaque: intersect, never interpret.
};

/// Device-local memory that placed resources share; used for transient aliasing (Charter §7.4).
/// The block is charged to `category`; resources placed in it are not charged again.
struct MemoryBlockDesc {
    std::uint64_t size = 0;
    std::uint32_t memoryTypeBits = 0; ///< Intersection of the placed resources' requirements.
    MemoryCategory category = MemoryCategory::TransientTargets;
    std::string_view debugName;
};

/// Places a resource at `offset` in `block`. Several resources may overlap; the caller (the
/// render graph) orders their use and treats each new occupant as uninitialized.
struct MemoryPlacement {
    MemoryBlockHandle block;
    std::uint64_t offset = 0;
};

inline constexpr std::uint64_t kWholeSize = ~std::uint64_t{0};

// --- Textures and samplers ----------------------------------------------------------------------

enum class Format : std::uint8_t {
    Undefined,
    R8Unorm,
    Rgba8Unorm,
    Rgba8Srgb,
    Bgra8Unorm,
    A2b10g10r10Unorm,
    R16Float,
    Rg16Float,
    Rgba16Float,
    R32Uint,
    Rg32Uint,
    Rgba32Uint,
    R32Float,
    Rg32Float,
    Rgb32Float, ///< Vertex data only (acceleration-structure input).
    Rgba32Float,
    D32Float,
    Bc1RgbUnorm, ///< 4x4 blocks of 8 bytes (sampled only).
    Bc7Unorm,    ///< 4x4 blocks of 16 bytes (sampled only).
    Bc7Srgb,     ///< 4x4 blocks of 16 bytes (sampled only).
    Bc6hUfloat,  ///< 4x4 blocks of 16 bytes (sampled only), unsigned half-float HDR.
};

[[nodiscard]] std::string_view toString(Format format) noexcept;
/// Size of one texel (or vertex element for Rgb32Float) in bytes; for block-compressed formats
/// the size of one block. 0 for Undefined.
[[nodiscard]] std::uint32_t bytesPerTexel(Format format) noexcept;
/// Texel block width and height: 4 for BC formats, 1 otherwise.
[[nodiscard]] std::uint32_t blockExtent(Format format) noexcept;
[[nodiscard]] bool isDepthFormat(Format format) noexcept;

enum class TextureUsage : std::uint8_t {
    None = 0,
    Sampled = 1U << 0U,         ///< Gets a slot in gSampledTextures.
    Storage = 1U << 1U,         ///< Gets a slot in gStorageTextures.
    ColorAttachment = 1U << 2U, ///< Dynamic-rendering color target.
    DepthAttachment = 1U << 3U, ///< Dynamic-rendering depth target.
    TransferSrc = 1U << 4U,
    TransferDst = 1U << 5U,
};
template <>
struct EnableBitmask<TextureUsage> : std::true_type {};

/// 2D textures only, which is all Phases 3–4 consume.
struct TextureDesc {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    /// > 1 makes a 3D texture: one mip, Sampled/Storage/Transfer usage only, bound in the 3D
    /// bindless arrays with their own slot numbering (gpu::kBindingSampledTextures3D).
    std::uint32_t depth = 1;
    std::uint32_t mipLevels = 1;
    Format format = Format::Undefined;
    TextureUsage usage = TextureUsage::None;
    MemoryCategory category = MemoryCategory::Textures;
    std::string_view debugName;
    /// Used by several queues at once, without ownership transfers.
    bool concurrent = false;
};

enum class Filter : std::uint8_t { Nearest, Linear };
enum class AddressMode : std::uint8_t { Repeat, ClampToEdge };

struct SamplerDesc {
    Filter magFilter = Filter::Linear;
    Filter minFilter = Filter::Linear;
    Filter mipFilter = Filter::Linear;
    AddressMode addressU = AddressMode::Repeat;
    AddressMode addressV = AddressMode::Repeat;
    AddressMode addressW = AddressMode::Repeat;
    /// 1 disables anisotropic filtering; at most 16.
    float maxAnisotropy = 1.0F;
};

// --- Synchronization (synchronization2 subset) --------------------------------------------------

enum class TextureLayout : std::uint8_t {
    Undefined,
    General,
    ColorAttachment,
    DepthAttachment,
    DepthReadOnly,
    ShaderReadOnly,
    TransferSrc,
    TransferDst,
    Present,
};

enum class PipelineStage : std::uint16_t {
    None = 0,
    DrawIndirect = 1U << 0U,
    TaskShader = 1U << 1U,
    MeshShader = 1U << 2U,
    FragmentShader = 1U << 3U,
    EarlyFragmentTests = 1U << 4U,
    LateFragmentTests = 1U << 5U,
    ColorAttachmentOutput = 1U << 6U,
    ComputeShader = 1U << 7U,
    Copy = 1U << 8U,
    Clear = 1U << 9U,
    AccelerationStructureBuild = 1U << 10U,
    Host = 1U << 11U,
    AllCommands = 1U << 12U,
};
template <>
struct EnableBitmask<PipelineStage> : std::true_type {};

enum class Access : std::uint32_t {
    None = 0,
    IndirectRead = 1U << 0U,
    ShaderSampledRead = 1U << 2U,
    ShaderStorageRead = 1U << 3U,
    ShaderStorageWrite = 1U << 4U,
    ColorAttachmentRead = 1U << 5U,
    ColorAttachmentWrite = 1U << 6U,
    DepthStencilRead = 1U << 7U,
    DepthStencilWrite = 1U << 8U,
    TransferRead = 1U << 9U,
    TransferWrite = 1U << 10U,
    AccelerationStructureRead = 1U << 11U,
    AccelerationStructureWrite = 1U << 12U,
    HostRead = 1U << 13U,
    MemoryRead = 1U << 15U,
    MemoryWrite = 1U << 16U,
};
template <>
struct EnableBitmask<Access> : std::true_type {};

struct StageAccess {
    PipelineStage stages = PipelineStage::None;
    Access access = Access::None;
};

struct GlobalBarrier {
    StageAccess src;
    StageAccess dst;
};

/// A queue ownership transfer (Charter §8.1) is requested by srcQueue != dstQueue. Record the
/// same barrier on both queues: on srcQueue it is the release half, on dstQueue the acquire
/// half, and the acquire submission must wait for the release submission. When both logical
/// queues share a physical family, the RHI drops the release half and turns the acquire half
/// into an ordinary barrier (the semaphore wait already orders memory).
struct BufferBarrier {
    BufferHandle buffer;
    StageAccess src;
    StageAccess dst;
    std::uint64_t offset = 0;
    std::uint64_t size = kWholeSize;
    QueueType srcQueue = QueueType::Graphics;
    QueueType dstQueue = QueueType::Graphics;
};

inline constexpr std::uint32_t kAllMips = ~std::uint32_t{0};

struct TextureBarrier {
    TextureHandle texture;
    StageAccess src;
    StageAccess dst;
    TextureLayout oldLayout = TextureLayout::Undefined;
    TextureLayout newLayout = TextureLayout::Undefined;
    std::uint32_t baseMip = 0;
    std::uint32_t mipCount = kAllMips;
    QueueType srcQueue = QueueType::Graphics;
    QueueType dstQueue = QueueType::Graphics;
};

/// A point on a queue's timeline: work submitted to `queue` up to `value` has completed once
/// the timeline semaphore reaches it.
struct SyncPoint {
    QueueType queue = QueueType::Graphics;
    std::uint64_t value = 0;
};

// --- Rendering ----------------------------------------------------------------------------------

enum class LoadOp : std::uint8_t { Load, Clear, DontCare };
enum class StoreOp : std::uint8_t { Store, DontCare };

struct ColorAttachment {
    TextureHandle texture;
    LoadOp load = LoadOp::Clear;
    StoreOp store = StoreOp::Store;
    std::array<float, 4> clearColor{};
};

/// Reverse-Z (Charter §4): depth clears to 0, the far plane.
struct DepthAttachment {
    TextureHandle texture;
    LoadOp load = LoadOp::Clear;
    StoreOp store = StoreOp::Store;
    /// Depth test without writes: the texture is in DepthReadOnly layout, `load` must not be
    /// Clear, and `store` is ignored (nothing is written back).
    bool readOnly = false;
};

/// Rectangle in framebuffer pixels.
struct RenderingArea {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

/// Attachments must already be in ColorAttachment / DepthAttachment (DepthReadOnly for a
/// read-only depth attachment) layout. The viewport is the standard Vulkan one over the render
/// area (NDC +Y down); projection matrices fold in the flip from +Y-up view space (Charter §4).
struct RenderingDesc {
    std::span<const ColorAttachment> colors;
    const DepthAttachment* depth = nullptr;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    /// Restricts load, draw and store to this rectangle. The viewport still spans width × height.
    std::optional<RenderingArea> area;
};

// --- Pipelines ----------------------------------------------------------------------------------

/// SPIR-V produced by the pinned Slang compiler (Charter §7.5).
struct ShaderStage {
    std::span<const std::uint32_t> spirv;
    std::string_view entryPoint;
};

struct ComputePipelineDesc {
    ShaderStage compute;
    std::string_view debugName;
    /// Subgroup size the pipeline must run with, with full subgroups, or 0 for the driver's
    /// choice. A non-zero value is a power of two within the device's subgroup-size range and
    /// divides the shader's workgroup X dimension. Cooperative-matrix kernels use 32
    /// (OptionalFeatures::cooperativeMatrix).
    std::uint32_t requiredSubgroupSize = 0;
};

enum class CullMode : std::uint8_t { None, Front, Back };
/// Fixed-function blend of one color attachment.
enum class ColorBlend : std::uint8_t {
    Replace,           ///< The fragment overwrites the attachment.
    PremultipliedOver, ///< dst = src + (1 - src.a) * dst, on every channel.
    Max,               ///< dst = max(src, dst), on every channel.
};

inline constexpr std::size_t kMaxColorAttachments = 8;

/// Task (optional) + mesh + fragment pipeline for dynamic rendering (Charter §9.1). There is no
/// vertex-input or legacy vertex-shader path.
struct MeshPipelineDesc {
    ShaderStage task; ///< Empty spirv: no task shader.
    ShaderStage mesh;
    ShaderStage fragment;
    std::span<const Format> colorFormats;
    /// Empty: every attachment is ColorBlend::Replace. Otherwise one entry per `colorFormats`.
    std::span<const ColorBlend> colorBlend;
    Format depthFormat = Format::Undefined;
    CullMode cullMode = CullMode::None;
    /// Cull mode is dynamic state: set it with CommandList::setCullMode() before each draw, and
    /// `cullMode` is ignored. One pipeline then serves single- and double-sided instances.
    bool dynamicCullMode = false;
    bool depthTest = false; ///< Reverse-Z: greater or equal passes.
    bool depthWrite = false;
    std::string_view debugName;
};

enum class PipelineStatus : std::uint8_t { Pending, Ready, Failed };

// --- Acceleration structures --------------------------------------------------------------------

struct BlasTriangles {
    BufferHandle vertexBuffer;
    std::uint64_t vertexOffset = 0;
    std::uint32_t vertexCount = 0;
    std::uint32_t vertexStride = 12;
    Format vertexFormat = Format::Rgb32Float;
    BufferHandle indexBuffer; ///< 32-bit indices; none: the vertices in order.
    std::uint64_t indexOffset = 0;
    std::uint32_t triangleCount = 0;
    bool opaque = true;
    /// AccelerationStructureInput with a gpu::Float3x4 at the offset (16-byte aligned) that a build
    /// moves the vertices with; none: identity. Creation only looks at whether there is one.
    BufferHandle transformBuffer;
    std::uint64_t transformOffset = 0;
};

enum class AccelerationStructureFlags : std::uint8_t {
    None = 0,
    AllowUpdate = 1U << 0U,
    PreferFastTrace = 1U << 1U,
    PreferFastBuild = 1U << 2U,
    /// BLAS only, with PreferFastTrace: the structure can report its compacted size and be copied
    /// into a smaller BLAS (CommandList::writeCompactedSize, Device::createCompactedBlas,
    /// CommandList::compactBlas).
    AllowCompaction = 1U << 3U,
};
template <>
struct EnableBitmask<AccelerationStructureFlags> : std::true_type {};

/// Geometry counts fix the size; later builds may use the same or fewer primitives.
struct BlasDesc {
    std::span<const BlasTriangles> geometries;
    AccelerationStructureFlags flags = AccelerationStructureFlags::PreferFastTrace;
    std::string_view debugName;
};

struct TlasDesc {
    std::uint32_t maxInstances = 0;
    AccelerationStructureFlags flags = AccelerationStructureFlags::PreferFastTrace;
    std::string_view debugName;
};

enum class BuildMode : std::uint8_t { Build, Update };

struct BlasBuild {
    AccelerationStructureHandle blas;
    std::span<const BlasTriangles> geometries;
    BuildMode mode = BuildMode::Build;
    std::uint64_t scratchOffset = 0;
};

struct AccelerationStructureSizes {
    std::uint64_t storage = 0;
    std::uint64_t buildScratch = 0;
    std::uint64_t updateScratch = 0;
};

/// GPU instance record, bit-identical to VkAccelerationStructureInstanceKHR. The transform maps
/// object space to the (camera-relative, Charter §6.3) world space, row-major 3x4.
struct AccelerationStructureInstance {
    gpu::Float3x4 transform;
    std::uint32_t customIndexAndMask; ///< customIndex in bits 0–23, mask in bits 24–31.
    std::uint32_t sbtOffsetAndFlags;  ///< SBT record offset in bits 0–23, flags in 24–31.
    std::uint64_t blasAddress;
};
static_assert(sizeof(AccelerationStructureInstance) == 64);
static_assert(std::is_trivially_copyable_v<AccelerationStructureInstance>);

/// Instance flag bits (bits 24–31 of sbtOffsetAndFlags).
inline constexpr std::uint32_t kInstanceForceOpaque = 0x4U;
/// Every triangle is a non-opaque candidate that the RayQuery loop commits or skips.
inline constexpr std::uint32_t kInstanceForceNoOpaque = 0x8U;

[[nodiscard]] constexpr AccelerationStructureInstance
makeInstance(const gpu::Float3x4& transform, std::uint64_t blasAddress,
             std::uint32_t customIndex = 0, std::uint32_t mask = 0xFFU,
             std::uint32_t flags = 0) noexcept {
    return AccelerationStructureInstance{
        .transform = transform,
        .customIndexAndMask = (customIndex & 0xFFFFFFU) | ((mask & 0xFFU) << 24U),
        .sbtOffsetAndFlags = (flags & 0xFFU) << 24U,
        .blasAddress = blasAddress,
    };
}

// --- Presentation -------------------------------------------------------------------------------

/// Output encoding of a swapchain (Charter §11.3, docs/rendering.md §10.1). The renderer writes
/// encoded values: sRGB transfer for Sdr, ST.2084 PQ over Rec.2020 primaries for Hdr10, and
/// linear Rec.709 at 1.0 per 80 nits, negative values allowed, for Scrgb (FP16,
/// EXTENDED_SRGB_LINEAR).
enum class DisplayEncoding : std::uint8_t { Sdr, Hdr10, Scrgb };

[[nodiscard]] std::string_view toString(DisplayEncoding encoding) noexcept;

/// Mastering metadata (VK_EXT_hdr_metadata, optional). Luminance in cd/m².
struct HdrMetadata {
    color::RgbColorSpace primaries = color::kRec2020;
    float maxLuminance = 1000.0F;
    float minLuminance = 0.001F;
    float maxContentLightLevel = 1000.0F;
    float maxFrameAverageLightLevel = 400.0F;
    bool operator==(const HdrMetadata&) const = default;
};

} // namespace kagami::rhi
