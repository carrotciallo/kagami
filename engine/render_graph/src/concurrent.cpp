// SPDX-License-Identifier: Apache-2.0
// CPU planning of concurrent resources: several queues use one at once (docs/render_graph.md).

#include "graph_impl.hpp"

#include <kagami/core/assert.hpp>

#include <utility>

namespace kagami::rg {

using rhi::PipelineStage;
using rhi::QueueType;
using rhi::StageAccess;

namespace {

ConcurrentTrack::Mode modeOf(const Use& use) {
    using Mode = ConcurrentTrack::Mode;
    if (use.access == Access::StorageShared) {
        return Mode::Shared;
    }
    return use.write ? Mode::Exclusive : Mode::Read;
}

/// The first scope of a layout transition that follows a wait on another queue.
constexpr StageAccess kAfterWait{.stages = PipelineStage::AllCommands, .access = rhi::Access::None};

void openEpoch(ConcurrentTrack& track, ConcurrentTrack::Mode mode, rhi::TextureLayout layout) {
    ++track.epoch;
    track.previous = std::exchange(track.current, ConcurrentTrack::kNoBatches);
    track.mode = mode;
    track.layout = layout;
}

/// The queue's first use after a barrier: what later ones have to follow.
void begin(ConcurrentTrack::Local& local, StageAccess use, bool write) {
    if (write) {
        local.lastWrite = use;
        local.readers = PipelineStage::None;
        local.visible = {};
        return;
    }
    local.lastWrite = {.stages = use.stages, .access = rhi::Access::None};
    local.readers = use.stages;
    local.visible = use;
}

} // namespace

bool RenderGraph::Impl::joins(std::uint32_t resource, const Use& use) const {
    const ConcurrentTrack& track = concurrentTracks[resource];
    const Mapping mapping = mapAccess(use.access, use.stages, resources[resource].kind);
    return modeOf(use) == track.mode && track.mode != ConcurrentTrack::Mode::Exclusive &&
           mapping.layout.value_or(track.layout) == track.layout;
}

void RenderGraph::Impl::initConcurrent(std::uint32_t resource) {
    const Resource& r = resources[resource];
    ConcurrentTrack& track = concurrentTracks[resource];
    track.touched = true;
    if (!r.imported || r.initial.access == Access::None) {
        return;
    }
    const Mapping initial = mapAccess(r.initial.access, r.initial.stages, r.kind);
    track.layout = initial.layout.value_or(rhi::TextureLayout::Undefined);
    auto& local = track.queues.at(static_cast<std::size_t>(r.initial.queue));
    local.epoch = track.epoch;
    if (isWrite(r.initial.access)) {
        track.mode = ConcurrentTrack::Mode::Exclusive;
        local.lastWrite = initial.stageAccess;
    } else {
        track.mode = ConcurrentTrack::Mode::Read;
        local.lastWrite = {.stages = initial.stageAccess.stages, .access = rhi::Access::None};
        local.readers = initial.stageAccess.stages;
        local.visible = initial.stageAccess;
    }
}

void RenderGraph::Impl::waitConcurrent(std::uint32_t resource, QueueType queue, const Use& use) {
    const ConcurrentTrack& track = concurrentTracks[resource];
    if (!track.touched) {
        initConcurrent(resource);
    }
    const bool joining = joins(resource, use);
    // A new epoch follows all of the current one, whose first use followed the one before. A use
    // that joins the epoch needs that one too, and a layout transition the epoch began with.
    for (const std::uint32_t batch : joining ? track.previous : track.current) {
        if (batch != kInvalidIndex) {
            requireWait(queue, batch);
        }
    }
    if (joining && track.transitioned != kInvalidIndex) {
        requireWait(queue, track.transitioned);
    }
}

void RenderGraph::Impl::waitImported(std::uint32_t resource, QueueType queue, std::uint32_t batch) {
    const Resource& r = resources[resource];
    ConcurrentTrack& track = concurrentTracks[resource];
    if (track.epoch != ConcurrentTrack::kImported || !r.imported) {
        return;
    }
    const auto q = static_cast<std::size_t>(queue);
    KAGAMI_ASSERT(r.wait || r.initial.access == Access::None || r.initial.queue == queue ||
                      waitedBatch.at(q).at(static_cast<std::size_t>(r.initial.queue)) !=
                          kInvalidIndex,
                  "a concurrent import used on another queue first needs a wait");
    ConcurrentTrack::Local& local = track.queues.at(q);
    if (r.wait && !local.waited) {
        externalWaits.emplace_back(batch, *r.wait);
        local.waited = true;
    }
}

void RenderGraph::Impl::applyConcurrent(std::uint32_t resource, QueueType queue, const Use& use,
                                        std::uint32_t batch, std::vector<Deferred>* trailingTo) {
    const Resource& r = resources[resource];
    ConcurrentTrack& track = concurrentTracks[resource];
    const Mapping mapping = mapAccess(use.access, use.stages, r.kind);
    const rhi::TextureLayout layout = mapping.layout.value_or(track.layout);
    const bool transitions = r.kind == ResourceKind::Texture && layout != track.layout;
    const bool opens = !joins(resource, use);
    const auto q = static_cast<std::size_t>(queue);
    ConcurrentTrack::Local& local = track.queues.at(q);
    waitImported(resource, queue, batch);
    PlannedBarrier barrier{.kind = barrierKind(r.kind),
                           .resource = resource,
                           .dst = mapping.stageAccess,
                           .oldLayout = track.layout,
                           .newLayout = layout,
                           .srcQueue = queue,
                           .dstQueue = queue};
    if (opens) {
        openEpoch(track, modeOf(use), layout);
        track.transitioned = transitions ? batch : kInvalidIndex;
    }
    // Work of this queue two epochs back lies behind the wait on the one between.
    if (local.epoch + 1 < track.epoch) {
        local = {.earliest = local.earliest};
    }
    const bool first = local.epoch != track.epoch; // Of this queue in the epoch.
    local.epoch = track.epoch;
    const bool writes = use.write && (opens || first);
    const StageAccess hazard{.stages = local.lastWrite.stages | local.readers,
                             .access = local.lastWrite.access};
    const auto emit = [&](StageAccess src) {
        barrier.src = src;
        if (trailingTo != nullptr) {
            trailingTo->push_back(Deferred{.owner = batch, .barrier = barrier});
        } else {
            addBarrier(local.earliest, barrier);
        }
    };
    if (writes || transitions) {
        if (hazard.stages != PipelineStage::None) {
            emit(hazard);
        } else if (transitions) {
            emit(track.previous == ConcurrentTrack::kNoBatches ? hazard : kAfterWait);
        }
        begin(local, mapping.stageAccess, use.write);
    } else if (!use.write) {
        if (local.lastWrite.stages != PipelineStage::None &&
            !covers(local.visible, mapping.stageAccess)) {
            emit(local.lastWrite);
        }
        local.visible = merge(local.visible, mapping.stageAccess);
        local.readers = local.readers | mapping.stageAccess.stages;
    } else {
        // StorageShared again: later uses of the queue still have to follow these stages.
        local.lastWrite = merge(local.lastWrite, mapping.stageAccess);
    }
    if (trailingTo == nullptr) {
        local.earliest = static_cast<std::uint32_t>(passBuilds.size());
    }
    track.current.at(q) = batch;
    track.lastBatch = batch;
}

void RenderGraph::Impl::exportConcurrent(std::uint32_t resource) {
    Resource& r = resources[resource];
    ConcurrentTrack& track = concurrentTracks[resource];
    if (r.final.access == Access::None) {
        r.exportBatch = track.lastBatch;
        return;
    }
    const QueueType queue = r.final.queue;
    const Use use{.resource = resource, .access = r.final.access, .stages = r.final.stages};
    waitConcurrent(resource, queue, use);
    // Whatever the next frame does on this queue follows what every other one still does here.
    for (const std::uint32_t batch : track.current) {
        if (batch != kInvalidIndex) {
            requireWait(queue, batch);
        }
    }
    std::uint32_t batch = openBatch.at(static_cast<std::size_t>(queue));
    if (batch == kInvalidIndex) {
        batch = track.current.at(static_cast<std::size_t>(queue));
    }
    if (batch == kInvalidIndex) {
        batch = ensureOpenBatch(queue);
    }
    applyConcurrent(resource, queue, use, batch, &trailing);
    r.exportBatch = batch;
}

} // namespace kagami::rg
