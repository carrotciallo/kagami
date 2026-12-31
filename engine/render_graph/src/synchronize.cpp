// SPDX-License-Identifier: Apache-2.0
// CPU planning: multi-queue batching, barrier derivation and plan compaction
// (docs/render_graph.md).

#include "graph_impl.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>

namespace kagami::rg {

using rhi::PipelineStage;
using rhi::QueueType;
using rhi::StageAccess;

bool covers(StageAccess visible, StageAccess wanted) {
    return (wanted.stages & visible.stages) == wanted.stages &&
           (wanted.access & visible.access) == wanted.access;
}

StageAccess merge(StageAccess lhs, StageAccess rhs) {
    return {lhs.stages | rhs.stages, lhs.access | rhs.access};
}

PlannedBarrier::Kind barrierKind(ResourceKind kind) {
    switch (kind) {
    case ResourceKind::Texture:
        return PlannedBarrier::Kind::Texture;
    case ResourceKind::Buffer:
        return PlannedBarrier::Kind::Buffer;
    case ResourceKind::AccelerationStructure:
        return PlannedBarrier::Kind::Global;
    }
    KAGAMI_ASSERT(false, "unknown ResourceKind");
    return PlannedBarrier::Kind::Global;
}

namespace {

/// Everything that must complete before the resource is overwritten or handed over.
StageAccess hazardScope(const Track& track) {
    return {track.lastWrite.stages | track.readers, track.lastWrite.access};
}

} // namespace

// --- Batches -------------------------------------------------------------------------------------

std::uint32_t RenderGraph::Impl::ensureOpenBatch(QueueType queue) {
    std::uint32_t& open = openBatch[static_cast<std::size_t>(queue)];
    if (open == kInvalidIndex) {
        batchBuilds.push_back(BatchBuild{.queue = queue});
        open = static_cast<std::uint32_t>(batchBuilds.size() - 1);
    }
    return open;
}

void RenderGraph::Impl::closeBatch(std::uint32_t batch) {
    BatchBuild& build = batchBuilds[batch];
    KAGAMI_ASSERT(build.closeOrder == kInvalidIndex, "batch closed twice");
    build.closeOrder = closedCount++;
    openBatch[static_cast<std::size_t>(build.queue)] = kInvalidIndex;
}

void RenderGraph::Impl::requireWait(QueueType queue, std::uint32_t batch) {
    const QueueType source = batchBuilds[batch].queue;
    if (source == queue) {
        return; // Same queue: submission order and barriers suffice.
    }
    const auto sourceIndex = static_cast<std::size_t>(source);
    // A wait also covers what the queue submits later.
    std::uint32_t& last = waitedBatch[static_cast<std::size_t>(queue)][sourceIndex];
    if (last != kInvalidIndex && last >= batch) {
        return;
    }
    last = batch;
    std::uint32_t current = openBatch[static_cast<std::size_t>(queue)];
    // Keep already-batched work from waiting on the new dependency, and submit it first: it may
    // start while the source is still recorded.
    if (current != kInvalidIndex && batchBuilds[current].passCount > 0) {
        closeBatch(current);
    }
    if (batchBuilds[batch].closeOrder == kInvalidIndex) {
        closeBatch(batch); // A batch only waits on closed (earlier-submitted) batches.
    }
    current = ensureOpenBatch(queue);
    std::uint32_t& waited = batchBuilds[current].waits[sourceIndex];
    waited = waited == kInvalidIndex ? batch : std::max(waited, batch);
}

// --- Barrier derivation --------------------------------------------------------------------------

// Every barrier waits for all earlier work of its stages, so passes overlap only between barriers.
// One that may go before an earlier pass joins the first there whose barriers wait for its stages
// already, or else the last with barriers of its own.
void RenderGraph::Impl::addBarrier(std::uint32_t earliest, const PlannedBarrier& barrier) {
    const auto current = static_cast<std::uint32_t>(passBuilds.size()) - 1;
    std::uint32_t at = current;
    for (std::uint32_t p = current + 1; p-- > earliest;) {
        const PassBuild& build = passBuilds[p];
        if (build.batch != passBuilds[current].batch || build.barrierCount == 0) {
            continue;
        }
        const bool waits = (build.barrierSources & barrier.src.stages) == barrier.src.stages;
        if (at == current || waits) {
            at = p;
        }
    }
    preBarriers.push_back(Deferred{.owner = at, .barrier = barrier});
    ++passBuilds[at].barrierCount;
    passBuilds[at].barrierSources = passBuilds[at].barrierSources | barrier.src.stages;
}

void RenderGraph::Impl::initTrack(std::uint32_t resource, QueueType queue, std::uint32_t batch) {
    const Resource& r = resources[resource];
    Track& track = tracks[resource];
    track.touched = true;
    if (r.wait) {
        externalWaits.emplace_back(batch, *r.wait);
    }
    if (r.imported && r.initial.access != Access::None) {
        const Mapping initial = mapAccess(r.initial.access, r.initial.stages, r.kind);
        track.queue = r.initial.queue;
        track.layout = initial.layout.value_or(rhi::TextureLayout::Undefined);
        if (isWrite(r.initial.access)) {
            track.lastWrite = initial.stageAccess;
        } else {
            track.lastWrite = {initial.stageAccess.stages, rhi::Access::None};
            track.readers = initial.stageAccess.stages;
            track.visible = initial.stageAccess;
        }
        if (track.queue != queue) {
            KAGAMI_ASSERT(false, "imported contents must be exported on the queue that uses them "
                                 "next; only concurrent resources may change queue");
        }
        return;
    }
    track.queue = queue;
    track.layout = rhi::TextureLayout::Undefined;
    if (r.swapchain.isValid()) {
        // Chain the first layout transition after the acquire wait, without making the
        // preceding compute work wait for the presentation engine.
        track.lastWrite = {kSwapchainAcquireStage, rhi::Access::None};
        return;
    }
    // A transient placed over earlier occupants depends on their last accesses.
    StageAccess previous;
    for (const auto& [successor, predecessor] : aliasPredecessors) {
        if (successor == resource) {
            previous = merge(previous, hazardScope(tracks[predecessor]));
            track.earliest = std::max(track.earliest, tracks[predecessor].lastPass + 1);
        }
    }
    if (previous.stages != PipelineStage::None) {
        addBarrier(track.earliest,
                   PlannedBarrier{.kind = PlannedBarrier::Kind::Global,
                                  .resource = resource,
                                  .src = previous,
                                  .dst = {PipelineStage::AllCommands,
                                          rhi::Access::MemoryRead | rhi::Access::MemoryWrite},
                                  .srcQueue = queue,
                                  .dstQueue = queue});
        if (r.kind == ResourceKind::Texture) {
            // The layout transition writes the image memory too: it is ordered only by its own
            // barrier's first scope, so that scope repeats the occupants' accesses (with their
            // writes made available) rather than relying on the sibling global barrier.
            track.lastWrite = previous;
        }
    }
}

void RenderGraph::Impl::transition(std::uint32_t resource, QueueType queue, const Mapping& mapping,
                                   bool write, bool shared, std::vector<Deferred>* acquire,
                                   std::uint32_t acquireOwner) {
    const Resource& r = resources[resource];
    Track& track = tracks[resource];
    const bool overlaps = shared && track.queue == queue &&
                          covers(StageAccess{track.shared, rhi::Access::None},
                                 StageAccess{mapping.stageAccess.stages, rhi::Access::None});
    if (overlaps) {
        return;
    }
    track.shared = shared ? mapping.stageAccess.stages : PipelineStage::None;
    const rhi::TextureLayout layout = mapping.layout.value_or(track.layout);
    const auto emit = [&](const PlannedBarrier& barrier) {
        if (acquire != nullptr) {
            acquire->push_back(Deferred{.owner = acquireOwner, .barrier = barrier});
        } else {
            addBarrier(track.earliest, barrier);
        }
    };
    const auto update = [&] {
        track.layout = layout;
        if (write) {
            track.lastWrite = mapping.stageAccess;
            track.readers = PipelineStage::None;
            track.visible = {};
        } else {
            track.lastWrite = {mapping.stageAccess.stages, rhi::Access::None};
            track.readers = mapping.stageAccess.stages;
            track.visible = mapping.stageAccess;
        }
    };
    PlannedBarrier barrier{.kind = barrierKind(r.kind),
                           .resource = resource,
                           .src = hazardScope(track),
                           .dst = mapping.stageAccess,
                           .oldLayout = track.layout,
                           .newLayout = layout,
                           .srcQueue = track.queue,
                           .dstQueue = queue};

    if (track.queue != queue) {
        KAGAMI_ASSERT(track.lastPass != kInvalidIndex, "ownership release without a pass");
        releases.push_back(Deferred{.owner = track.lastPass, .barrier = barrier});
        emit(barrier);
        update();
        track.queue = queue;
        return;
    }
    barrier.srcQueue = queue;
    barrier.dstQueue = queue;
    const bool layoutChange = r.kind == ResourceKind::Texture && layout != track.layout;
    if (!write && !layoutChange) {
        if (!covers(track.visible, mapping.stageAccess)) {
            if (track.lastWrite.stages != PipelineStage::None) {
                barrier.src = track.lastWrite;
                emit(barrier);
            }
            track.visible = merge(track.visible, mapping.stageAccess);
        }
        track.readers = track.readers | mapping.stageAccess.stages;
        return;
    }
    if (barrier.src.stages != PipelineStage::None || layoutChange) {
        emit(barrier);
    }
    update();
}

void RenderGraph::Impl::applyUse(std::uint32_t resource, std::uint32_t livePass, QueueType queue,
                                 const Use& use) {
    const Resource& r = resources[resource];
    const std::uint32_t batch = openBatch[static_cast<std::size_t>(queue)];
    if (r.concurrent()) {
        applyConcurrent(resource, queue, use, batch, nullptr);
        return;
    }
    Track& track = tracks[resource];
    if (!track.touched) {
        initTrack(resource, queue, batch);
    }
    if (r.swapchain.isValid()) {
        KAGAMI_ASSERT(track.lastBatch == kInvalidIndex || track.lastBatch == batch,
                      "every use of a swapchain image must fall into one batch");
    }
    transition(resource, queue, mapAccess(use.access, use.stages, r.kind), use.write,
               use.access == Access::StorageShared, nullptr, 0);
    track.lastPass = livePass;
    track.earliest = livePass + 1;
    track.lastBatch = batch;
}

void RenderGraph::Impl::applyExport(std::uint32_t resource) {
    Resource& r = resources[resource];
    if (r.concurrent()) {
        exportConcurrent(resource);
        return;
    }
    const Track& track = tracks[resource];
    const QueueType queue = r.final.queue;
    if (r.final.access == Access::None) {
        r.exportBatch = track.lastBatch;
        return;
    }
    const Mapping mapping = mapAccess(r.final.access, r.final.stages, r.kind);
    if (!track.touched) {
        const std::uint32_t batch = ensureOpenBatch(queue);
        initTrack(resource, queue, batch);
        const std::size_t before = preBarriers.size();
        transition(resource, queue, mapping, false, false, &trailing, batch);
        // initTrack may have queued alias barriers in preBarriers; imports never alias.
        KAGAMI_ASSERT(preBarriers.size() == before, "unexpected pre-pass barrier for an export");
        r.exportBatch = batch;
        if (r.swapchain.isValid()) {
            markPresenting(batch);
        }
        return;
    }
    if (track.queue != queue) {
        requireWait(queue, track.lastBatch);
        const std::uint32_t batch = ensureOpenBatch(queue);
        transition(resource, queue, mapping, false, false, &trailing, batch);
        r.exportBatch = batch;
        return;
    }
    // Same queue: the final barrier ends the batch, where no pass has to wait for it.
    transition(resource, queue, mapping, false, false, &trailing, track.lastBatch);
    r.exportBatch = track.lastBatch;
    if (r.swapchain.isValid()) {
        markPresenting(track.lastBatch);
    }
}

void RenderGraph::Impl::markPresenting(std::uint32_t batch) {
    // A submission carries one acquire wait and one present signal.
    KAGAMI_ASSERT(!batchBuilds[batch].presents,
                  "one swapchain per batch: present further swapchains from separate passes "
                  "split by a dependency, or from separate graphs");
    batchBuilds[batch].presents = true;
}

void RenderGraph::Impl::deriveSynchronization() {
    tracks.assign(resources.size(), Track{});
    concurrentTracks.assign(resources.size(), ConcurrentTrack{});
    for (auto& sources : waitedBatch) {
        sources.fill(kInvalidIndex);
    }
    batchBuilds.clear();
    passBuilds.clear();
    preBarriers.clear();
    releases.clear();
    trailing.clear();
    externalWaits.clear();
    openBatch.fill(kInvalidIndex);
    closedCount = 0;
    for (Resource& r : resources) {
        r.exportBatch = kInvalidIndex;
    }

    for (std::uint32_t position = 0; position < liveOrder.size(); ++position) {
        const Pass& pass = passes[liveOrder[position]];
        const std::span<const Use> passUses = std::span(uses).subspan(pass.firstUse, pass.useCount);
        for (const Use& use : passUses) {
            if (resources[use.resource].concurrent()) {
                waitConcurrent(use.resource, pass.queue, use);
                continue;
            }
            const Track& track = tracks[use.resource];
            if (track.touched && track.queue != pass.queue && track.lastBatch != kInvalidIndex) {
                requireWait(pass.queue, track.lastBatch);
            }
        }
        const std::uint32_t batch = ensureOpenBatch(pass.queue);
        ++batchBuilds[batch].passCount;
        passBuilds.push_back(PassBuild{.pass = liveOrder[position], .batch = batch});
        for (const Use& use : passUses) {
            applyUse(use.resource, position, pass.queue, use);
        }
    }
    for (std::uint32_t r = 0; r < resources.size(); ++r) {
        KAGAMI_ASSERT(resources[r].exported || !resources[r].swapchain.isValid(),
                      "swapchain images must be exported with Access::Present");
        if (resources[r].exported) {
            applyExport(r);
        }
    }
}

// --- Plan layout ---------------------------------------------------------------------------------

void RenderGraph::Impl::finalizePlan() {
    for (const QueueType queue :
         {QueueType::Graphics, QueueType::AsyncCompute, QueueType::Transfer}) {
        if (const std::uint32_t open = openBatch[static_cast<std::size_t>(queue)];
            open != kInvalidIndex) {
            closeBatch(open);
        }
    }
    const auto batchCount = static_cast<std::uint32_t>(batchBuilds.size());
    KAGAMI_ASSERT(closedCount == batchCount, "every batch is closed");
    batchFinal.assign(batchCount, kInvalidIndex);
    for (std::uint32_t b = 0; b < batchCount; ++b) {
        batchFinal[batchBuilds[b].closeOrder] = b; // final index -> creation index
    }

    // Pass, trailing-barrier and external-wait ranges, in submission order.
    for (const Deferred& entry : trailing) {
        ++batchBuilds[entry.owner].trailingCount;
    }
    for (const auto& [batch, point] : externalWaits) {
        ++batchBuilds[batch].externalCount;
    }
    for (const Deferred& entry : releases) {
        ++passBuilds[entry.owner].releaseCount;
    }
    std::uint32_t barrierOffset = 0;
    for (PassBuild& build : passBuilds) {
        build.firstBarrier = barrierOffset;
        barrierOffset += build.barrierCount;
        build.barrierCount = 0; // Counted again as they are placed.
    }
    plan.barriers.resize(barrierOffset);
    for (const Deferred& entry : preBarriers) {
        PassBuild& build = passBuilds[entry.owner];
        plan.barriers[build.firstBarrier + build.barrierCount++] = entry.barrier;
    }
    std::uint32_t passOffset = 0;
    std::uint32_t externalOffset = 0;
    for (const std::uint32_t creation : batchFinal) {
        BatchBuild& build = batchBuilds[creation];
        build.firstPass = build.passCursor = passOffset;
        passOffset += build.passCount;
        build.firstExternal = build.externalCursor = externalOffset;
        externalOffset += build.externalCount;
    }
    for (PassBuild& build : passBuilds) {
        build.firstRelease = build.releaseCursor = static_cast<std::uint32_t>(plan.barriers.size());
        plan.barriers.resize(plan.barriers.size() + build.releaseCount);
    }
    for (const std::uint32_t creation : batchFinal) {
        BatchBuild& build = batchBuilds[creation];
        build.firstTrailing = build.trailingCursor =
            static_cast<std::uint32_t>(plan.barriers.size());
        plan.barriers.resize(plan.barriers.size() + build.trailingCount);
    }
    for (const Deferred& entry : releases) {
        plan.barriers[passBuilds[entry.owner].releaseCursor++] = entry.barrier;
    }
    for (const Deferred& entry : trailing) {
        plan.barriers[batchBuilds[entry.owner].trailingCursor++] = entry.barrier;
    }
    plan.externalWaits.resize(externalOffset);
    for (const auto& [batch, point] : externalWaits) {
        plan.externalWaits[batchBuilds[batch].externalCursor++] = point;
    }

    plan.passes.resize(passBuilds.size());
    for (const PassBuild& build : passBuilds) {
        BatchBuild& batch = batchBuilds[build.batch];
        plan.passes[batch.passCursor++] = PlannedPass{.pass = build.pass,
                                                      .batch = batch.closeOrder,
                                                      .firstBarrier = build.firstBarrier,
                                                      .barrierCount = build.barrierCount,
                                                      .firstRelease = build.firstRelease,
                                                      .releaseCount = build.releaseCount};
    }

    plan.batches.resize(batchCount);
    for (std::uint32_t final = 0; final < batchCount; ++final) {
        const BatchBuild& build = batchBuilds[batchFinal[final]];
        PlannedBatch& batch = plan.batches[final];
        batch = PlannedBatch{.queue = build.queue,
                             .firstPass = build.firstPass,
                             .passCount = build.passCount,
                             .firstExternalWait = build.firstExternal,
                             .externalWaitCount = build.externalCount,
                             .firstTrailing = build.firstTrailing,
                             .trailingCount = build.trailingCount,
                             .presents = build.presents};
        for (std::size_t q = 0; q < rhi::kQueueTypeCount; ++q) {
            if (build.waits[q] != kInvalidIndex) {
                batch.waits[q] = batchBuilds[build.waits[q]].closeOrder;
                KAGAMI_ASSERT(batch.waits[q] < final, "a batch waits only on earlier batches");
            }
        }
    }
    for (Resource& r : resources) {
        if (r.exportBatch != kInvalidIndex) {
            r.exportBatch = batchBuilds[r.exportBatch].closeOrder;
        }
    }
}

} // namespace kagami::rg
