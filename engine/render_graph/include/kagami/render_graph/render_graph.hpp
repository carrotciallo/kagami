// SPDX-License-Identifier: Apache-2.0
#pragma once

// Declarative per-frame render graph (docs/render_graph.md, Charter §8). The graph owns every
// GPU synchronization decision above the RHI: barriers, layouts, queue-family ownership
// transfers, cross-queue timeline waits, transient allocation and aliasing, culling and pass
// timing.

#include <kagami/core/error.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/rhi/types.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace kagami::rg {

inline constexpr std::uint32_t kInvalidIndex = ~std::uint32_t{0};

/// A version of a graph resource. Every write returns a new version; reads must name the
/// current one, so declaration order stays a valid execution order.
template <typename Tag>
struct ResourceId {
    std::uint32_t index = kInvalidIndex;
    std::uint32_t version = 0;
    [[nodiscard]] constexpr bool isValid() const noexcept { return index != kInvalidIndex; }
    friend constexpr bool operator==(ResourceId, ResourceId) noexcept = default;
};

struct TextureTag;
struct BufferTag;
struct AccelerationStructureTag;
using TextureId = ResourceId<TextureTag>;
using BufferId = ResourceId<BufferTag>;
using AccelerationStructureId = ResourceId<AccelerationStructureTag>;

/// Graph-level uses of a resource. Each maps to RHI stages/accesses and, for textures, a layout.
enum class Access : std::uint8_t {
    None,         ///< Import/export only: contents undefined (import) or discarded.
    SampledRead,  ///< Texture sampled in shaders (ShaderReadOnly).
    StorageRead,  ///< Storage image / storage or BDA buffer read in shaders (General).
    StorageWrite, ///< Storage read-modify-write in shaders (General).
    /// StorageWrite by atomics, or by passes that touch none of each other's texels: consecutive
    /// passes with this access run at the same time, in no order.
    StorageShared,
    ColorAttachmentWrite,
    DepthAttachmentWrite,
    DepthAttachmentRead, ///< Read-only depth test (DepthReadOnly; set DepthAttachment::readOnly).
    TransferSrc,
    TransferDst,  ///< Copies and fills.
    IndirectRead, ///< Arguments; with shader stages, those read the buffer as storage too.
    AccelerationStructureBuildInput, ///< Buffer: vertices, indices or instances of a build.
    AccelerationStructureScratch,    ///< Buffer: build scratch.
    AccelerationStructureWrite,      ///< Structure: build or update destination.
    AccelerationStructureBuildRead,  ///< Structure: BLAS read by a TLAS build.
    AccelerationStructureRead,       ///< Structure: ray queries in shaders.
    Present,                         ///< Export only: swapchain image handed to presentation.
    HostRead,                        ///< Export only: buffer read by the CPU after the frame.
};

[[nodiscard]] std::string_view toString(Access access) noexcept;
[[nodiscard]] bool isWrite(Access access) noexcept;

/// Shader stages of a shader access (SampledRead, StorageRead/Write, AccelerationStructureRead).
enum class ShaderStages : std::uint8_t {
    None = 0,
    Task = 1U << 0U,
    Mesh = 1U << 1U,
    Fragment = 1U << 2U,
    Compute = 1U << 3U,
};

[[nodiscard]] constexpr ShaderStages operator|(ShaderStages lhs, ShaderStages rhs) noexcept {
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): flag combinations.
    return static_cast<ShaderStages>(static_cast<std::uint8_t>(lhs) |
                                     static_cast<std::uint8_t>(rhs));
}

/// State of an imported resource before the frame, or of an exported one after it.
struct ResourceState {
    Access access = Access::None;
    ShaderStages stages = ShaderStages::None;
    rhi::QueueType queue = rhi::QueueType::Graphics;
};

struct ImportDesc {
    /// Last GPU use before this frame. Access::None means no earlier GPU access to order
    /// against (host-written buffers, fresh resources); textures then start Undefined, which
    /// discards their contents.
    ResourceState state;
    /// Work the first batch touching the resource must wait for (e.g. last frame's producer).
    std::optional<rhi::SyncPoint> wait;
    std::string_view name;
};

/// Synchronization the RHI is asked for. Only the CPU plan exposes these (for tests).
struct PlannedBarrier {
    enum class Kind : std::uint8_t { Global, Buffer, Texture };
    Kind kind = Kind::Global;
    std::uint32_t resource = kInvalidIndex; ///< Graph resource index.
    rhi::StageAccess src;
    rhi::StageAccess dst;
    rhi::TextureLayout oldLayout = rhi::TextureLayout::Undefined;
    rhi::TextureLayout newLayout = rhi::TextureLayout::Undefined;
    rhi::QueueType srcQueue = rhi::QueueType::Graphics;
    rhi::QueueType dstQueue = rhi::QueueType::Graphics;
};

struct PlannedPass {
    std::uint32_t pass = kInvalidIndex; ///< Declared pass index.
    std::uint32_t batch = kInvalidIndex;
    std::uint32_t firstBarrier = 0; ///< Barriers recorded before the pass ...
    std::uint32_t barrierCount = 0;
    std::uint32_t firstRelease = 0; ///< ... and after it (ownership releases).
    std::uint32_t releaseCount = 0;
};

struct PlannedBatch {
    rhi::QueueType queue = rhi::QueueType::Graphics;
    std::uint32_t firstPass = 0; ///< Range in Plan::passes (consecutive on this queue).
    std::uint32_t passCount = 0;
    /// Index in Plan::batches of the latest batch waited on per queue, or kInvalidIndex.
    std::array<std::uint32_t, rhi::kQueueTypeCount> waits{kInvalidIndex, kInvalidIndex,
                                                          kInvalidIndex};
    std::uint32_t firstExternalWait = 0; ///< Range in Plan::externalWaits.
    std::uint32_t externalWaitCount = 0;
    std::uint32_t firstTrailing = 0; ///< Barriers after the last pass (exports).
    std::uint32_t trailingCount = 0;
    bool presents = false; ///< Waits for the acquired swapchain image and presents it.
};

struct TransientPlacement {
    std::uint32_t resource = kInvalidIndex;
    std::uint64_t offset = 0;
    std::uint64_t size = 0;
    std::uint32_t firstUse = 0; ///< Live pass order indices (inclusive).
    std::uint32_t lastUse = 0;
};

/// The compiled frame. Batches are listed in submission order.
struct Plan {
    std::vector<bool> livePasses; ///< Indexed by declared pass.
    std::vector<PlannedPass> passes;
    std::vector<PlannedBatch> batches;
    std::vector<PlannedBarrier> barriers;
    std::vector<rhi::SyncPoint> externalWaits;
    std::vector<TransientPlacement> transients;
    std::uint64_t transientBytes = 0; ///< Sum of live transient sizes.
    std::uint64_t blockBytes = 0;     ///< Memory block size after aliasing.
    std::uint32_t memoryTypeBits = 0;

    [[nodiscard]] std::span<const PlannedBarrier> barriersBefore(const PlannedPass& pass) const {
        return std::span(barriers).subspan(pass.firstBarrier, pass.barrierCount);
    }
    [[nodiscard]] std::span<const PlannedBarrier> releasesAfter(const PlannedPass& pass) const {
        return std::span(barriers).subspan(pass.firstRelease, pass.releaseCount);
    }
    [[nodiscard]] std::span<const PlannedBarrier> trailing(const PlannedBatch& batch) const {
        return std::span(barriers).subspan(batch.firstTrailing, batch.trailingCount);
    }
};

/// Supplies placement requirements for transients during compile(). The device-backed oracle
/// is used by execute(); CPU tests pass their own.
class MemoryOracle {
public:
    virtual ~MemoryOracle() = default;
    [[nodiscard]] virtual Result<rhi::MemoryRequirements>
    requirements(const rhi::TextureDesc& desc) const = 0;
    [[nodiscard]] virtual Result<rhi::MemoryRequirements>
    requirements(const rhi::BufferDesc& desc) const = 0;
    /// VkPhysicalDeviceLimits::bufferImageGranularity: buffers and optimal-tiling textures
    /// placed in one block must not share a page of this size.
    [[nodiscard]] virtual std::uint64_t bufferImageGranularity() const = 0;

protected:
    MemoryOracle() = default;
    MemoryOracle(const MemoryOracle&) = default;
    MemoryOracle& operator=(const MemoryOracle&) = default;
    MemoryOracle(MemoryOracle&&) = default;
    MemoryOracle& operator=(MemoryOracle&&) = default;
};

class RenderGraph;

/// Handed to a pass callback while it records.
class PassContext {
public:
    [[nodiscard]] rhi::CommandList& commands() const noexcept { return *commands_; }
    [[nodiscard]] rhi::Device& device() const noexcept { return *device_; }
    [[nodiscard]] rhi::TextureHandle texture(TextureId id) const;
    [[nodiscard]] rhi::BufferHandle buffer(BufferId id) const;
    [[nodiscard]] rhi::AccelerationStructureHandle
    accelerationStructure(AccelerationStructureId id) const;

private:
    friend class RenderGraph;
    PassContext(const RenderGraph& graph, rhi::Device& device, rhi::CommandList& commands)
        : graph_(&graph), device_(&device), commands_(&commands) {}
    const RenderGraph* graph_;
    rhi::Device* device_;
    rhi::CommandList* commands_;
};

/// Inline, non-allocating pass callback. Captures must be trivially copyable (handles, ids,
/// pointers, small PODs) and fit kCapacity bytes.
class PassCallback {
public:
    static constexpr std::size_t kCapacity = 64;

    PassCallback() = default;

    template <typename F>
        requires(!std::is_same_v<std::remove_cvref_t<F>, PassCallback> &&
                 std::is_invocable_v<const std::remove_cvref_t<F>&, PassContext&>)
    explicit PassCallback(F&& function) noexcept : invoke_(&invokeStored<std::remove_cvref_t<F>>) {
        using Stored = std::remove_cvref_t<F>;
        static_assert(sizeof(Stored) <= kCapacity, "pass callback captures exceed kCapacity");
        static_assert(alignof(Stored) <= alignof(std::max_align_t));
        static_assert(std::is_trivially_copyable_v<Stored> &&
                          std::is_trivially_destructible_v<Stored>,
                      "pass callbacks capture trivially copyable values only");
        ::new (static_cast<void*>(storage_.data())) Stored(std::forward<F>(function));
    }

    [[nodiscard]] explicit operator bool() const noexcept { return invoke_ != nullptr; }
    void operator()(PassContext& context) const { invoke_(storage_.data(), context); }

private:
    template <typename Stored>
    static void invokeStored(const std::byte* storage, PassContext& context) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): inline callback storage.
        (*std::launder(reinterpret_cast<const Stored*>(storage)))(context);
    }

    alignas(std::max_align_t) std::array<std::byte, kCapacity> storage_{};
    void (*invoke_)(const std::byte*, PassContext&) = nullptr;
};

/// Declares the accesses of the pass most recently added. Each resource may be used once per
/// pass.
class PassBuilder {
public:
    void read(TextureId texture, Access access, ShaderStages stages = ShaderStages::None);
    void read(BufferId buffer, Access access, ShaderStages stages = ShaderStages::None);
    void read(AccelerationStructureId structure, Access access,
              ShaderStages stages = ShaderStages::None);
    [[nodiscard]] TextureId write(TextureId texture, Access access,
                                  ShaderStages stages = ShaderStages::None);
    [[nodiscard]] BufferId write(BufferId buffer, Access access,
                                 ShaderStages stages = ShaderStages::None);
    [[nodiscard]] AccelerationStructureId write(AccelerationStructureId structure, Access access);
    /// Keeps the pass alive without consumers (readbacks, presentation, external effects).
    void sideEffect();

private:
    friend class RenderGraph;
    PassBuilder(RenderGraph& graph, std::uint32_t pass) : graph_(&graph), pass_(pass) {}
    RenderGraph* graph_;
    std::uint32_t pass_;
};

/// Device ticks of one pass, published kFramesInFlight frames after it ran.
struct PassTiming {
    std::string_view name; ///< Valid until the next execute().
    rhi::QueueType queue = rhi::QueueType::Graphics;
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
};

class RenderGraph {
public:
    /// `device` may be null for CPU-only planning (compile() with an explicit oracle).
    explicit RenderGraph(rhi::Device* device = nullptr);
    ~RenderGraph();
    RenderGraph(const RenderGraph&) = delete;
    RenderGraph& operator=(const RenderGraph&) = delete;
    RenderGraph(RenderGraph&&) = delete;
    RenderGraph& operator=(RenderGraph&&) = delete;

    /// Starts a new frame declaration; keeps container capacity and cached transients.
    void reset();
    /// Retires the cached transients of every frame slot, for a caller that is about to allocate
    /// other memory of their category (a resize). Device::waitIdle() then refunds them.
    void releaseTransients();

    /// Transient resources live for this frame only and may share memory. Names and descriptor
    /// strings must stay valid until execute() returns.
    [[nodiscard]] TextureId createTexture(const rhi::TextureDesc& desc);
    /// Device-local only.
    [[nodiscard]] BufferId createBuffer(const rhi::BufferDesc& desc);

    [[nodiscard]] TextureId importTexture(rhi::TextureHandle texture, const ImportDesc& desc);
    /// The image of the current acquireNextImage(); the batch that uses it waits for the
    /// acquire and presents. Export it with Access::Present.
    [[nodiscard]] TextureId importSwapchainImage(rhi::SwapchainHandle swapchain,
                                                 rhi::TextureHandle image,
                                                 std::string_view name = "swapchain");
    [[nodiscard]] BufferId importBuffer(rhi::BufferHandle buffer, const ImportDesc& desc);
    [[nodiscard]] AccelerationStructureId
    importAccelerationStructure(rhi::AccelerationStructureHandle structure, const ImportDesc& desc);

    /// `callback` runs while the pass records; see PassCallback for capture limits.
    [[nodiscard]] PassBuilder addPass(std::string_view name, rhi::QueueType queue,
                                      PassCallback callback);
    template <typename F>
        requires(!std::is_same_v<std::remove_cvref_t<F>, PassCallback>)
    [[nodiscard]] PassBuilder addPass(std::string_view name, rhi::QueueType queue, F&& callback) {
        return addPass(name, queue, PassCallback(std::forward<F>(callback)));
    }

    /// Marks a final state for an imported resource and keeps its producers alive.
    void exportTexture(TextureId texture, const ResourceState& state);
    void exportBuffer(BufferId buffer, const ResourceState& state);
    void exportAccelerationStructure(AccelerationStructureId structure, const ResourceState& state);

    /// Plans the frame on the CPU. Called by execute(); public for tests.
    Result<void> compile(const MemoryOracle& oracle);
    [[nodiscard]] const Plan& plan() const noexcept;

    /// Compiles, places transients, records and submits every batch. Requires a device and a
    /// frame opened by rhi::Device::beginFrame().
    Result<void> execute();

    /// Timeline point after which an exported resource is in its final state (valid after
    /// execute()).
    [[nodiscard]] rhi::SyncPoint exportSyncPoint(TextureId texture) const;
    [[nodiscard]] rhi::SyncPoint exportSyncPoint(BufferId buffer) const;
    [[nodiscard]] rhi::SyncPoint exportSyncPoint(AccelerationStructureId structure) const;

    /// Pass timings of the frame recycled by the last beginFrame() (kFramesInFlight frames
    /// before the current one), in submission order.
    [[nodiscard]] std::span<const PassTiming> passTimings() const noexcept;
    /// Publish the retired slot after beginFrame(), without executing a new graph.
    void collectFrameTimings();
    /// The device frame (rhi::Device::frameIndex()) whose passes passTimings() lists. Callers
    /// that pair timings with their own per-frame state match on it.
    [[nodiscard]] std::uint64_t passTimingsFrame() const noexcept;

    struct Impl;

private:
    friend class PassBuilder;
    friend class PassContext;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::rg
