// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_graph/render_graph.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::rg {

// The acquire wait and the first swapchain image barrier share this execution stage.
inline constexpr rhi::PipelineStage kSwapchainAcquireStage =
    rhi::PipelineStage::ColorAttachmentOutput;

enum class ResourceKind : std::uint8_t { Texture, Buffer, AccelerationStructure };

struct Mapping {
    rhi::StageAccess stageAccess;
    std::optional<rhi::TextureLayout> layout; ///< Textures only; nullopt for buffers.
};

struct Resource {
    ResourceKind kind = ResourceKind::Texture;
    bool imported = false;
    bool exported = false;
    rhi::TextureDesc textureDesc;
    rhi::BufferDesc bufferDesc;
    // Physical objects: set at import, or by execute() for transients.
    rhi::TextureHandle texture;
    rhi::BufferHandle buffer;
    rhi::AccelerationStructureHandle structure;
    rhi::SwapchainHandle swapchain;
    bool concurrentImport = false; ///< Imports carry no description; the device knows.
    ResourceState initial;
    std::optional<rhi::SyncPoint> wait;
    ResourceState final;
    std::uint32_t version = 0;                 ///< Current version while declaring.
    std::uint32_t lastUsePass = kInvalidIndex; ///< Most recent pass declaring this resource.
    std::uint32_t exportBatch = kInvalidIndex; ///< Final batch index after compile().

    [[nodiscard]] bool concurrent() const {
        return kind == ResourceKind::AccelerationStructure || concurrentImport ||
               textureDesc.concurrent || bufferDesc.concurrent;
    }
};

struct Use {
    std::uint32_t resource = kInvalidIndex;
    Access access = Access::None;
    ShaderStages stages = ShaderStages::None;
    bool write = false;
};

struct Pass {
    std::string_view name;
    rhi::QueueType queue = rhi::QueueType::Graphics;
    PassCallback callback;
    std::uint32_t firstUse = 0;
    std::uint32_t useCount = 0;
    bool sideEffect = false;
};

/// GPU state of a resource while barriers are derived.
struct Track {
    bool touched = false;
    rhi::QueueType queue = rhi::QueueType::Graphics;
    rhi::TextureLayout layout = rhi::TextureLayout::Undefined;
    rhi::StageAccess lastWrite;
    rhi::PipelineStage readers = rhi::PipelineStage::None;
    rhi::StageAccess visible;
    /// The stages of the StorageShared passes since the last other use; None after another.
    rhi::PipelineStage shared = rhi::PipelineStage::None;
    std::uint32_t lastPass = kInvalidIndex; ///< Index into the temporary pass list.
    /// The first pass that a barrier on the resource may precede: past lastPass, and past the last
    /// uses of what the memory held before.
    std::uint32_t earliest = 0;
    std::uint32_t lastBatch = kInvalidIndex; ///< Creation index of that pass's batch.
};

/// GPU state of a concurrent resource. Its uses form epochs: reads of one layout, StorageShared
/// uses, or one other write. The queues of an epoch do not wait for each other, only for the epoch
/// before.
struct ConcurrentTrack {
    enum class Mode : std::uint8_t { Exclusive, Read, Shared };
    static constexpr std::uint32_t kImported = 1; ///< The epoch before the frame's first use.
    struct Local {
        std::uint32_t epoch = 0;    ///< Of the queue's last use; 0 for none.
        std::uint32_t earliest = 0; ///< As Track::earliest.
        bool waited = false;        ///< Has the import's wait.
        rhi::StageAccess lastWrite;
        rhi::PipelineStage readers = rhi::PipelineStage::None;
        rhi::StageAccess visible;
    };
    using Batches = std::array<std::uint32_t, rhi::kQueueTypeCount>;
    static constexpr Batches kNoBatches{kInvalidIndex, kInvalidIndex, kInvalidIndex};
    bool touched = false;
    Mode mode = Mode::Exclusive;
    rhi::TextureLayout layout = rhi::TextureLayout::Undefined;
    std::uint32_t epoch = kImported;
    std::array<Local, rhi::kQueueTypeCount> queues{};
    Batches current = kNoBatches;               ///< Each queue's last batch in the epoch.
    Batches previous = kNoBatches;              ///< The same of the epoch before.
    std::uint32_t transitioned = kInvalidIndex; ///< The batch whose layout transition opened it.
    std::uint32_t lastBatch = kInvalidIndex;
};

/// Batch bookkeeping during compile(), indexed by creation order.
struct BatchBuild {
    rhi::QueueType queue = rhi::QueueType::Graphics;
    std::array<std::uint32_t, rhi::kQueueTypeCount> waits{kInvalidIndex, kInvalidIndex,
                                                          kInvalidIndex};
    std::uint32_t closeOrder = kInvalidIndex;
    std::uint32_t passCount = 0;
    std::uint32_t firstPass = 0; ///< Grouping offsets and cursors used by finalizePlan().
    std::uint32_t passCursor = 0;
    std::uint32_t firstTrailing = 0;
    std::uint32_t trailingCount = 0;
    std::uint32_t trailingCursor = 0;
    std::uint32_t firstExternal = 0;
    std::uint32_t externalCount = 0;
    std::uint32_t externalCursor = 0;
    bool presents = false;
};

struct PassBuild {
    std::uint32_t pass = kInvalidIndex;
    std::uint32_t batch = kInvalidIndex; ///< Creation index.
    std::uint32_t firstBarrier = 0;
    std::uint32_t barrierCount = 0;
    rhi::PipelineStage barrierSources = rhi::PipelineStage::None; ///< What they wait for.
    std::uint32_t firstRelease = 0;
    std::uint32_t releaseCount = 0;
    std::uint32_t releaseCursor = 0;
};

struct Deferred {
    std::uint32_t owner = kInvalidIndex; ///< Temporary pass index or batch creation index.
    PlannedBarrier barrier;
};

struct Lifetime {
    std::uint32_t first = kInvalidIndex;
    std::uint32_t last = 0;
    std::uint8_t queues = 0; ///< Bit per QueueType.
    bool texture = false;    ///< Optimal-tiling image (packed apart from linear buffers).
    rhi::MemoryRequirements requirements;
};

struct TimingRecord {
    std::array<char, 48> name{};
    std::uint8_t nameLength = 0;
    rhi::QueueType queue = rhi::QueueType::Graphics;
    std::uint32_t begin = 0;
    std::uint32_t end = 0;
};

struct PhysicalTexture {
    rhi::TextureDesc desc; ///< debugName cleared: names do not outlive a frame.
    rhi::TextureHandle handle;
};

struct PhysicalBuffer {
    rhi::BufferDesc desc; ///< debugName cleared: names do not outlive a frame.
    rhi::BufferHandle handle;
};

struct PhysicalEntry {
    std::uint64_t offset = 0;
    std::variant<PhysicalTexture, PhysicalBuffer> payload;
};

struct SlotCache {
    rhi::MemoryBlockHandle block;
    std::uint64_t size = 0;
    std::uint32_t memoryTypeBits = 0;
    std::vector<PhysicalEntry> entries;
    std::vector<TimingRecord> timings;
    std::uint64_t timingFrame = 0; ///< Frame whose passes `timings` describes.
};

struct RenderGraph::Impl {
    rhi::Device* device = nullptr;
    std::vector<Resource> resources;
    std::vector<Use> uses;
    std::vector<Pass> passes;
    Plan plan;
    bool compiled = false;

    // compile() scratch, kept for capacity.
    std::vector<bool> needed;
    std::vector<std::uint32_t> liveOrder;
    std::vector<Lifetime> lifetimes;
    std::vector<Track> tracks;
    std::vector<ConcurrentTrack> concurrentTracks; ///< Of the resources that are concurrent().
    std::vector<BatchBuild> batchBuilds;
    std::vector<PassBuild> passBuilds;
    std::vector<Deferred> preBarriers; ///< Owned by passes; finalizePlan() groups them.
    std::vector<Deferred> releases;
    std::vector<Deferred> trailing;
    std::vector<std::pair<std::uint32_t, rhi::SyncPoint>> externalWaits; ///< (batch, point)
    std::vector<std::uint32_t> batchFinal;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> occupied;
    std::vector<std::uint32_t> transientOrder;
    /// (successor, predecessor) resource pairs sharing memory, predecessor ending first.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> aliasPredecessors;
    std::array<std::uint32_t, rhi::kQueueTypeCount> openBatch{kInvalidIndex, kInvalidIndex,
                                                              kInvalidIndex};
    /// [queue][source]: the last batch of `source` that a batch of `queue` waits on so far.
    std::array<std::array<std::uint32_t, rhi::kQueueTypeCount>, rhi::kQueueTypeCount> waitedBatch{};
    std::uint32_t closedCount = 0;

    // execute() state.
    std::array<SlotCache, rhi::kFramesInFlight> slots;
    std::vector<rhi::SyncPoint> batchSignals;
    std::vector<rhi::SyncPoint> waitScratch;
    std::vector<rhi::GlobalBarrier> globalScratch;
    std::vector<rhi::BufferBarrier> bufferScratch;
    std::vector<rhi::TextureBarrier> textureScratch;
    std::vector<TimingRecord> published;
    std::uint64_t publishedFrame = 0; ///< Frame whose passes `timings` lists.
    std::vector<PassTiming> timings;

    std::uint32_t addUse(std::uint32_t pass, std::uint32_t resource, ResourceKind kind,
                         std::uint32_t version, Access access, ShaderStages stages, bool write);
    std::uint32_t addResource(Resource resource);
    void exportResource(std::uint32_t resource, ResourceKind kind, std::uint32_t version,
                        const ResourceState& state);

    // compile() steps (compile.cpp, synchronize.cpp).
    void cull();
    void computeLifetimes();
    [[nodiscard]] std::uint64_t firstFit(const Lifetime& lifetime);
    void separateTextureRegion(std::uint64_t granularity);
    Result<void> placeTransients(const MemoryOracle& oracle);
    void deriveSynchronization();
    void applyUse(std::uint32_t resource, std::uint32_t livePass, rhi::QueueType queue,
                  const Use& use);
    void applyExport(std::uint32_t resource);
    /// Places a barrier before the pass being planned, or before an earlier one that has some.
    /// `earliest`: Track::earliest.
    void addBarrier(std::uint32_t earliest, const PlannedBarrier& barrier);
    void initTrack(std::uint32_t resource, rhi::QueueType queue, std::uint32_t batch);
    /// Moves `resource` to the state `mapping` on `queue`. Acquire-side barriers go to
    /// `acquire` (pre-pass barriers when null); releases follow the last pass on the old queue.
    void transition(std::uint32_t resource, rhi::QueueType queue, const Mapping& mapping,
                    bool write, bool shared, std::vector<Deferred>* acquire,
                    std::uint32_t acquireOwner);
    // Concurrent resources (concurrent.cpp): the batches a use waits for, then its barriers, which
    // go to `trailingTo` when it is an export.
    void initConcurrent(std::uint32_t resource);
    [[nodiscard]] bool joins(std::uint32_t resource, const Use& use) const;
    void waitConcurrent(std::uint32_t resource, rhi::QueueType queue, const Use& use);
    /// Before the first use of an import: `batch` waits for what the application asked for.
    void waitImported(std::uint32_t resource, rhi::QueueType queue, std::uint32_t batch);
    void applyConcurrent(std::uint32_t resource, rhi::QueueType queue, const Use& use,
                         std::uint32_t batch, std::vector<Deferred>* trailingTo);
    void exportConcurrent(std::uint32_t resource);
    void requireWait(rhi::QueueType queue, std::uint32_t batch);
    std::uint32_t ensureOpenBatch(rhi::QueueType queue);
    void closeBatch(std::uint32_t batch);
    void markPresenting(std::uint32_t batch);
    void finalizePlan();

    // execute() steps (execute.cpp).
    Result<void> preparePhysical(SlotCache& slot);
    [[nodiscard]] bool cacheMatches(const SlotCache& slot) const;
    /// Allocates a block for every slot without one: the plan of one frame is normally that of the
    /// next, so a budget that cannot hold them all fails now, before anything is submitted.
    Result<void> createBlocks();
    Result<void> createPhysical(SlotCache& slot);
    /// Retires the slot's placed resources and keeps its memory block.
    void releaseEntries(SlotCache& slot, rhi::Retire when) const;
    /// Retires the placed resources and the memory block.
    void releaseSlot(SlotCache& slot) const;
    Result<rhi::SyncPoint> submitBatch(const RenderGraph& graph, SlotCache& slot,
                                       std::uint32_t index);
    void publishTimings(SlotCache& slot);
    /// Tracy GPU zones for `timings` (no-op without KAGAMI_ENABLE_TRACY).
    void emitProfilerZones();
    void recordBarriers(rhi::CommandList& list, std::span<const PlannedBarrier> barriers);
    [[nodiscard]] rhi::SyncPoint exportSyncPoint(std::uint32_t index, ResourceKind kind) const;
    [[nodiscard]] const Resource& resource(std::uint32_t index, ResourceKind kind) const;
};

[[nodiscard]] bool covers(rhi::StageAccess visible, rhi::StageAccess wanted);
[[nodiscard]] rhi::StageAccess merge(rhi::StageAccess lhs, rhi::StageAccess rhs);
[[nodiscard]] PlannedBarrier::Kind barrierKind(ResourceKind kind);
/// Stages, accesses and layout of a graph access for a resource kind.
[[nodiscard]] Mapping mapAccess(Access access, ShaderStages stages, ResourceKind kind);

} // namespace kagami::rg
