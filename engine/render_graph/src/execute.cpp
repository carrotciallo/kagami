// SPDX-License-Identifier: Apache-2.0
// Execution: physical transients, recording, submission and pass timing
// (docs/render_graph.md).

#include "graph_impl.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/profile.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <type_traits>
#include <utility>

namespace kagami::rg {

namespace {

class DeviceOracle final : public MemoryOracle {
public:
    explicit DeviceOracle(const rhi::Device& device) : device_(&device) {}
    [[nodiscard]] Result<rhi::MemoryRequirements>
    requirements(const rhi::TextureDesc& desc) const override {
        return device_->memoryRequirements(desc);
    }
    [[nodiscard]] Result<rhi::MemoryRequirements>
    requirements(const rhi::BufferDesc& desc) const override {
        return device_->memoryRequirements(desc);
    }
    [[nodiscard]] std::uint64_t bufferImageGranularity() const override {
        return device_->bufferImageGranularity();
    }

private:
    const rhi::Device* device_;
};

bool sameDesc(const rhi::TextureDesc& lhs, const rhi::TextureDesc& rhs) {
    return lhs.width == rhs.width && lhs.height == rhs.height && lhs.depth == rhs.depth &&
           lhs.mipLevels == rhs.mipLevels && lhs.format == rhs.format && lhs.usage == rhs.usage;
}

bool sameDesc(const rhi::BufferDesc& lhs, const rhi::BufferDesc& rhs) {
    return lhs.size == rhs.size && lhs.usage == rhs.usage;
}

} // namespace

void RenderGraph::Impl::releaseEntries(SlotCache& slot, rhi::Retire when) const {
    for (const PhysicalEntry& entry : slot.entries) {
        std::visit(
            [&](const auto& item) {
                using T = std::decay_t<decltype(item)>;
                if constexpr (std::is_same_v<T, PhysicalTexture>) {
                    device->destroyTexture(item.handle, when);
                } else {
                    static_assert(std::is_same_v<T, PhysicalBuffer>);
                    device->destroyBuffer(item.handle, when);
                }
            },
            entry.payload);
    }
    slot.entries.clear();
}

void RenderGraph::Impl::releaseSlot(SlotCache& slot) const {
    releaseEntries(slot, rhi::Retire::AfterSubmitted);
    if (slot.block.isValid()) {
        device->destroyMemoryBlock(slot.block);
    }
    slot.block = {};
    slot.size = 0;
    slot.memoryTypeBits = 0;
}

bool RenderGraph::Impl::cacheMatches(const SlotCache& slot) const {
    if (slot.size < plan.blockBytes || slot.memoryTypeBits != plan.memoryTypeBits ||
        slot.entries.size() != plan.transients.size()) {
        return false;
    }
    for (std::size_t i = 0; i < plan.transients.size(); ++i) {
        const TransientPlacement& placement = plan.transients[i];
        const Resource& r = resources[placement.resource];
        const PhysicalEntry& entry = slot.entries[i];
        const bool same =
            entry.offset == placement.offset &&
            std::visit(
                [&](const auto& item) {
                    using T = std::decay_t<decltype(item)>;
                    if constexpr (std::is_same_v<T, PhysicalTexture>) {
                        return r.kind == ResourceKind::Texture &&
                               sameDesc(item.desc, r.textureDesc);
                    } else {
                        static_assert(std::is_same_v<T, PhysicalBuffer>);
                        return r.kind == ResourceKind::Buffer && sameDesc(item.desc, r.bufferDesc);
                    }
                },
                entry.payload);
        if (!same) {
            return false;
        }
    }
    return true;
}

Result<void> RenderGraph::Impl::preparePhysical(SlotCache& slot) {
    if (plan.transients.empty()) {
        return {};
    }
    if (!cacheMatches(slot)) {
        const auto fits = [&](const SlotCache& s) {
            return s.size >= plan.blockBytes && s.memoryTypeBits == plan.memoryTypeBits;
        };
        // The old entries go before new ones take their memory: destroying a buffer after another
        // one got its device addresses would drop these from the tracking of GPU-assisted
        // validation.
        if (fits(slot)) {
            // Common: a pass came or went. Only the slot's previous frame used the entries, and
            // beginFrame() waited for it.
            releaseEntries(slot, rhi::Retire::Now);
        } else {
            // A larger block also releases every other slot's block that cannot hold this plan, so
            // that a plan change (an accumulation mode switch) does not charge the new block next
            // to the old blocks of every frame slot (#119). Waiting refunds them.
            for (SlotCache& other : slots) {
                if (!fits(other)) {
                    releaseSlot(other);
                }
            }
            if (auto idle = device->waitIdle(); !idle) {
                return idle;
            }
        }
        auto created = createBlocks();
        if (created) {
            created = createPhysical(slot);
        }
        if (!created) {
            std::ranges::for_each(slots, [&](SlotCache& s) { releaseSlot(s); });
            return created;
        }
    }
    for (std::size_t i = 0; i < plan.transients.size(); ++i) {
        Resource& r = resources[plan.transients[i].resource];
        std::visit(
            [&](const auto& item) {
                using T = std::decay_t<decltype(item)>;
                if constexpr (std::is_same_v<T, PhysicalTexture>) {
                    r.texture = item.handle;
                } else {
                    static_assert(std::is_same_v<T, PhysicalBuffer>);
                    r.buffer = item.handle;
                }
            },
            slot.entries[i].payload);
    }
    return {};
}

Result<void> RenderGraph::Impl::createBlocks() {
    if (plan.transients.empty()) {
        return {};
    }
    const auto missing = static_cast<std::uint64_t>(
        std::ranges::count_if(slots, [](const SlotCache& slot) { return !slot.block.isValid(); }));
    if (missing == 0) {
        return {};
    }
    constexpr auto kCategory = rhi::MemoryCategory::TransientTargets;
    const auto memory = device->memoryStats().categories[static_cast<std::size_t>(kCategory)];
    // The RHI charges each already-allocated block separately. Reject a batch that cannot fit
    // before allocating any of it. Used bytes already include allocations awaiting retirement.
    if (memory.used > memory.budget || plan.blockBytes > (memory.budget - memory.used) / missing) {
        return makeError(ErrorCode::OutOfMemory,
                         std::format("memory budget '{}' exceeded: {} + {} x {} > {} bytes",
                                     rhi::toString(kCategory), memory.used, missing,
                                     plan.blockBytes, memory.budget));
    }
    for (SlotCache& slot : slots) {
        if (slot.block.isValid()) {
            continue;
        }
        auto block =
            device->createMemoryBlock(rhi::MemoryBlockDesc{.size = plan.blockBytes,
                                                           .memoryTypeBits = plan.memoryTypeBits,
                                                           .category = kCategory,
                                                           .debugName = "render_graph.transients"});
        if (!block) {
            return std::unexpected(block.error());
        }
        slot.block = *block;
        slot.size = plan.blockBytes;
        slot.memoryTypeBits = plan.memoryTypeBits;
    }
    return {};
}

Result<void> RenderGraph::Impl::createPhysical(SlotCache& slot) {
    for (const TransientPlacement& placement : plan.transients) {
        const Resource& r = resources[placement.resource];
        const rhi::MemoryPlacement where{.block = slot.block, .offset = placement.offset};
        if (r.kind == ResourceKind::Texture) {
            auto texture = device->createTexture(r.textureDesc, where);
            if (!texture) {
                return std::unexpected(texture.error());
            }
            rhi::TextureDesc desc = r.textureDesc;
            desc.debugName = {};
            slot.entries.push_back(
                PhysicalEntry{.offset = placement.offset,
                              .payload = PhysicalTexture{.desc = desc, .handle = *texture}});
        } else {
            KAGAMI_ASSERT(r.kind == ResourceKind::Buffer, "transients are textures or buffers");
            auto buffer = device->createBuffer(r.bufferDesc, where);
            if (!buffer) {
                return std::unexpected(buffer.error());
            }
            rhi::BufferDesc desc = r.bufferDesc;
            desc.debugName = {};
            slot.entries.push_back(
                PhysicalEntry{.offset = placement.offset,
                              .payload = PhysicalBuffer{.desc = desc, .handle = *buffer}});
        }
    }
    return {};
}

void RenderGraph::Impl::publishTimings(SlotCache& slot) {
    timings.clear();
    published.clear();
    // Records are only meaningful for the frame the RHI just resolved.
    if (slot.timingFrame + rhi::kFramesInFlight != device->frameIndex()) {
        return;
    }
    published.assign(slot.timings.begin(), slot.timings.end());
    publishedFrame = slot.timingFrame;
    for (const TimingRecord& record : published) {
        const std::span<const std::uint64_t> resolved = device->resolvedTimestamps(record.queue);
        // Unavailable queries (an abandoned or failed submission) resolve to 0.
        if (record.begin < resolved.size() && record.end < resolved.size() &&
            resolved[record.begin] != 0 && resolved[record.end] != 0) {
            timings.push_back(
                PassTiming{.name = std::string_view(record.name.data(), record.nameLength),
                           .queue = record.queue,
                           .begin = resolved[record.begin],
                           .end = resolved[record.end]});
        }
    }
}

void RenderGraph::Impl::recordBarriers(rhi::CommandList& list,
                                       std::span<const PlannedBarrier> barriers) {
    if (barriers.empty()) {
        return;
    }
    globalScratch.clear();
    bufferScratch.clear();
    textureScratch.clear();
    for (const PlannedBarrier& barrier : barriers) {
        const Resource& r = resources[barrier.resource];
        switch (barrier.kind) {
        case PlannedBarrier::Kind::Global:
            globalScratch.push_back(rhi::GlobalBarrier{.src = barrier.src, .dst = barrier.dst});
            break;
        case PlannedBarrier::Kind::Buffer:
            bufferScratch.push_back(rhi::BufferBarrier{.buffer = r.buffer,
                                                       .src = barrier.src,
                                                       .dst = barrier.dst,
                                                       .srcQueue = barrier.srcQueue,
                                                       .dstQueue = barrier.dstQueue});
            break;
        case PlannedBarrier::Kind::Texture:
            textureScratch.push_back(rhi::TextureBarrier{.texture = r.texture,
                                                         .src = barrier.src,
                                                         .dst = barrier.dst,
                                                         .oldLayout = barrier.oldLayout,
                                                         .newLayout = barrier.newLayout,
                                                         .srcQueue = barrier.srcQueue,
                                                         .dstQueue = barrier.dstQueue});
            break;
        }
    }
    list.barrier(globalScratch, bufferScratch, textureScratch);
}

Result<rhi::SyncPoint> RenderGraph::Impl::submitBatch(const RenderGraph& graph, SlotCache& slot,
                                                      std::uint32_t index) {
    const PlannedBatch& batch = plan.batches[index];
    auto list = device->beginCommandList(batch.queue);
    if (!list) {
        return std::unexpected(list.error());
    }
    for (const PlannedPass& planned :
         std::span(plan.passes).subspan(batch.firstPass, batch.passCount)) {
        const Pass& pass = passes[planned.pass];
        recordBarriers(*list, plan.barriersBefore(planned));
        list->beginPass(pass.name);
        const auto begin = list->writeTimestamp(rhi::PipelineStage::AllCommands);
        PassContext context(graph, *device, *list);
        pass.callback(context);
        const auto end = list->writeTimestamp(rhi::PipelineStage::AllCommands);
        list->endPass();
        recordBarriers(*list, plan.releasesAfter(planned));
        if (begin && end) {
            TimingRecord record{.queue = batch.queue, .begin = *begin, .end = *end};
            const std::size_t length = std::min(pass.name.size(), record.name.size());
            std::memcpy(record.name.data(), pass.name.data(), length);
            record.nameLength = static_cast<std::uint8_t>(length);
            slot.timings.push_back(record);
        }
    }
    recordBarriers(*list, plan.trailing(batch));

    waitScratch.clear();
    for (const std::uint32_t waited : batch.waits) {
        if (waited != kInvalidIndex) {
            waitScratch.push_back(batchSignals[waited]);
        }
    }
    const auto external =
        std::span(plan.externalWaits).subspan(batch.firstExternalWait, batch.externalWaitCount);
    waitScratch.insert(waitScratch.end(), external.begin(), external.end());
    rhi::SwapchainHandle swapchain;
    if (batch.presents) {
        for (const Resource& r : resources) {
            if (r.swapchain.isValid() && r.exportBatch == index) {
                swapchain = r.swapchain;
            }
        }
    }
    const std::array<rhi::CommandList, 1> lists{*list};
    return device->submit(rhi::SubmitDesc{.queue = batch.queue,
                                          .commandLists = lists,
                                          .waits = waitScratch,
                                          .swapchain = swapchain,
                                          .acquireWaitStage = kSwapchainAcquireStage});
}

Result<void> RenderGraph::execute() {
    KAGAMI_PROFILE_ZONE("RenderGraph::execute");
    Impl& d = *impl_;
    KAGAMI_ASSERT(d.device != nullptr, "execute() needs a device");
    const rhi::Device& device = *d.device;
    SlotCache& slot = d.slots[device.frameIndex() % rhi::kFramesInFlight];
    // A second execute() in the same frame would reuse transient memory still in use by the
    // first one's submissions.
    KAGAMI_ASSERT(slot.timingFrame != device.frameIndex(),
                  "a render graph executes at most once per frame");
    d.publishTimings(slot);
    d.emitProfilerZones();

    const DeviceOracle oracle(device);
    if (auto compiled = compile(oracle); !compiled) {
        return std::unexpected(compiled.error());
    }
    if (auto prepared = d.preparePhysical(slot); !prepared) {
        return std::unexpected(prepared.error());
    }
    slot.timings.clear();
    slot.timingFrame = device.frameIndex();
    d.batchSignals.clear();
    for (std::uint32_t b = 0; b < d.plan.batches.size(); ++b) {
        auto signal = d.submitBatch(*this, slot, b);
        if (!signal) {
            // Earlier batches may already run, so the frame cannot be retried like one whose
            // allocations failed: do not report that error's code.
            Error error = signal.error();
            if (error.code == ErrorCode::OutOfMemory) {
                error.code = ErrorCode::Internal;
            }
            return std::unexpected(std::move(error));
        }
        d.batchSignals.push_back(*signal);
    }
    return {};
}

} // namespace kagami::rg
