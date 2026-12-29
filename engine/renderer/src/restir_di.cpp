// SPDX-License-Identifier: Apache-2.0
// ReSTIR DI passes (docs/rendering.md §4.2): di_presample (receiver-independent light tiles),
// di_candidates (initial candidates, visibility and temporal reuse) and di_reuse (spatial reuse,
// shading, and the light of the sun and the sky). The final reservoirs persist with their surfaces
// in a ping-pong buffer pair for the next frame's temporal reuse.

#include "renderer_impl.hpp"

#include <cstdint>
#include <string_view>

namespace kagami::renderer {

namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};

} // namespace

void Renderer::Impl::declareDirectLighting() {
    // Instances are known by their index, which holds while none come or go.
    const bool blockersKnown = diHistoryValid && diHistoryInstances == instanceCount;
    // Only temporal frames import the histories, and a reset leaves the old ones in place.
    const bool averages = framesSinceReset > 0 && ids.denoiserIn[kDnSlow + 2].isValid();
    const auto importHistory = [&](const HistoryBuffer& h, std::string_view name) {
        return graph.importBuffer(
            h.buffer,
            rg::ImportDesc{.state = h.written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    ids.diHistoryIn = importHistory(diHistory[historyParity], "di_history_in");
    ids.diHistoryOut = importHistory(diHistory[1 - historyParity], "di_history_out");
    // Once DI is done with it, the same buffer holds the sparse GI samples, one per cell of at
    // least two pixels (indirect.cpp): transient buffers only alias over identical ranges.
    static_assert(sizeof(gpu::GiSample) <= sizeof(gpu::DiReservoir));
    const std::uint64_t pixels = std::uint64_t{allocExtent.width} * allocExtent.height;
    ids.diReservoirs =
        graph.createBuffer(rhi::BufferDesc{.size = pixels * sizeof(gpu::DiReservoir),
                                           .usage = rhi::BufferUsage::Storage,
                                           .category = rhi::MemoryCategory::TransientTargets,
                                           .debugName = "reservoirs"});
    ids.diTiles = graph.createBuffer(rhi::BufferDesc{
        .size = std::uint64_t{gpu::kDiTileCount} * gpu::kDiTileSize * sizeof(gpu::DiTileSample),
        .usage = rhi::BufferUsage::Storage,
        .category = rhi::MemoryCategory::TransientTargets,
        .debugName = "di_tiles"});
    {
        auto pass =
            graph.addPass("di_presample", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.diPresample);
                c.commands().pushConstants(gpu::DiPresampleParams{
                    .frame = frameAddress, .tiles = device->bufferAddress(c.buffer(ids.diTiles))});
                c.commands().dispatch((gpu::kDiTileCount * gpu::kDiTileSize) / 64, 1, 1);
            });
        readShading(pass);
        ids.diTiles = pass.write(ids.diTiles, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass(
            "di_candidates", rhi::QueueType::Graphics,
            [this, blockersKnown, averages](rg::PassContext& c) {
                c.commands().bindPipeline(lighting.diCandidates);
                c.commands().pushConstants(gpu::DiCandidatesParams{
                    .frame = frameAddress,
                    .gbuffer = gbufferSlots(c),
                    .motion = storageSlot(c, ids.motion),
                    .dynamic = dynamicAgeValid ? storageSlot(c, ids.denoiserIn[kDnDynamic])
                                               : gpu::kNoDynamicAge,
                    .directHistory = averages ? storageSlot(c, ids.denoiserIn[kDnSlow + 2])
                                              : gpu::kNoDirectHistory,
                    .emission = storageSlot(c, ids.signals[4]),
                    .reuse = (diTemporal != 0 ? gpu::kDiReuseTemporal : 0) |
                             (diSpatial != 0 ? gpu::kDiReuseSpatial : 0) |
                             (blockersKnown ? gpu::kDiReuseBlockers : 0),
                    .history = device->bufferAddress(c.buffer(ids.diHistoryIn)),
                    .reservoirs = device->bufferAddress(c.buffer(ids.diReservoirs)),
                    .tiles = device->bufferAddress(c.buffer(ids.diTiles))});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readShading(pass);
        pass.read(ids.diTiles, rg::Access::StorageRead, kCompute);
        pass.read(ids.motion, rg::Access::StorageRead, kCompute);
        pass.read(ids.diHistoryIn, rg::Access::StorageRead, kCompute);
        if (dynamicAgeValid) {
            pass.read(ids.denoiserIn[kDnDynamic], rg::Access::StorageRead, kCompute);
        }
        if (averages) {
            pass.read(ids.denoiserIn[kDnSlow + 2], rg::Access::StorageRead, kCompute);
        }
        ids.signals[4] = pass.write(ids.signals[4], rg::Access::StorageWrite, kCompute);
        ids.diReservoirs = pass.write(ids.diReservoirs, rg::Access::StorageWrite, kCompute);
    }
    {
        const bool checkUncovered = blockersKnown && dynamicLighting;
        auto pass = graph.addPass(
            "di_reuse", rhi::QueueType::Graphics,
            [this, checkUncovered, pixels](rg::PassContext& c) {
                const auto historyOut = device->bufferAddress(c.buffer(ids.diHistoryOut));
                const auto blockerOffset = pixels * sizeof(gpu::DiHistory);
                const auto hitOffset = blockerOffset + (pixels * sizeof(std::uint32_t));
                gpu::DiReuseParams params{.frame = frameAddress,
                                          .gbuffer = gbufferSlots(c),
                                          .signals = signalSlots(c),
                                          .spatial = diSpatial,
                                          .blockers = historyOut + blockerOffset,
                                          .hits = historyOut + hitOffset,
                                          .reservoirs =
                                              device->bufferAddress(c.buffer(ids.diReservoirs)),
                                          .history = historyOut};
                if (checkUncovered) {
                    const auto previous = device->bufferAddress(c.buffer(ids.diHistoryIn));
                    params.motion = storageSlot(c, ids.motion);
                    params.previousBlockers = previous + blockerOffset;
                    params.previousHits = previous + hitOffset;
                }
                c.commands().bindPipeline(lighting.diReuse);
                c.commands().pushConstants(params);
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readShading(pass);
        pass.read(ids.diReservoirs, rg::Access::StorageRead, kCompute);
        if (checkUncovered) {
            pass.read(ids.motion, rg::Access::StorageRead, kCompute);
            pass.read(ids.diHistoryIn, rg::Access::StorageRead, kCompute);
        }
        addToSignals(pass);
        ids.signals[5] = pass.write(ids.signals[5], rg::Access::StorageWrite, kCompute);
        ids.diHistoryOut = pass.write(ids.diHistoryOut, rg::Access::StorageWrite, kCompute);
    }
    // Exported by declareIndirectLighting(), whose temporal reuse reads the surfaces.
}

} // namespace kagami::renderer
