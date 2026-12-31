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

void Renderer::Impl::declareLightTiles() {
    ids.diTiles = graph.createBuffer(rhi::BufferDesc{
        .size = std::uint64_t{gpu::kDiTileCount} * gpu::kDiTileSize * sizeof(gpu::DiTileSample),
        .usage = rhi::BufferUsage::Storage,
        .category = rhi::MemoryCategory::TransientTargets,
        .debugName = "di_tiles",
        .concurrent = true});
    auto pass = addLightingPass("di_presample", [this](rg::PassContext& c) {
        c.commands().bindPipeline(pipelines.diPresample);
        c.commands().pushConstants(gpu::DiPresampleParams{
            .frame = frameAddress, .tiles = device->bufferAddress(c.buffer(ids.diTiles))});
        c.commands().dispatch((gpu::kDiTileCount * gpu::kDiTileSize) / 64, 1, 1);
    });
    readShading(pass);
    ids.diTiles = pass.write(ids.diTiles, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::importDirectHistory() {
    const auto import = [&](const HistoryBuffer& h, std::string_view name) {
        return graph.importBuffer(
            h.buffer,
            rg::ImportDesc{.state = h.written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    ids.diHistoryIn = import(diHistory[historyParity], "di_history_in");
    ids.diHistoryOut = import(diHistory[1 - historyParity], "di_history_out");
}

void Renderer::Impl::declareDirectCandidates() {
    // Instances are known by their index, which holds while none come or go.
    const bool blockersKnown = diHistoryValid && diHistoryInstances == instanceCount;
    // Only temporal frames import the histories, and a reset leaves the old ones in place.
    const bool averages = framesSinceReset > 0 && ids.denoiserIn[kDnSlow + 2].isValid();
    const std::uint64_t pixels = std::uint64_t{allocExtent.width} * allocExtent.height;
    ids.diReservoirs =
        graph.createBuffer(rhi::BufferDesc{.size = pixels * sizeof(gpu::DiReservoir),
                                           .usage = rhi::BufferUsage::Storage,
                                           .category = rhi::MemoryCategory::TransientTargets,
                                           .debugName = "reservoirs"});
    {
        auto pass =
            addLightingPass("di_candidates", [this, blockersKnown, averages](rg::PassContext& c) {
                c.commands().bindPipeline(lighting.diCandidates);
                c.commands().pushConstants(gpu::DiCandidatesParams{
                    .frame = frameAddress,
                    .gbuffer = gbufferSlots(c),
                    .motion = storageSlot(c, ids.motion),
                    .dynamic = dynamicAgeValid ? storageSlot(c, ids.denoiserIn[kDnDynamic])
                                               : gpu::kNoDynamicAge,
                    .directHistory = averages ? storageSlot(c, ids.denoiserIn[kDnSlow + 2])
                                              : gpu::kNoDirectHistory,
                    .marks = device->bufferAddress(c.buffer(ids.marks)),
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
        ids.marks = pass.write(ids.marks, rg::Access::StorageShared, kCompute);
        ids.diReservoirs = pass.write(ids.diReservoirs, rg::Access::StorageWrite, kCompute);
    }
}

void Renderer::Impl::declareNetworkDirect() {
    auto pass = addLightingPass("network_direct", [this](rg::PassContext& c) {
        const gpu::NetworkDirectParams params{.frame = frameAddress,
                                              .tiles = device->bufferAddress(c.buffer(ids.diTiles)),
                                              .gbuffer = gbufferSlots(c),
                                              .signals = signalSlots(c)};
        // Each pixel belongs to one of them.
        for (const auto pipeline : {lighting.networkDirect, lighting.networkDirectSmooth}) {
            c.commands().bindPipeline(pipeline);
            c.commands().pushConstants(params);
            c.commands().dispatch(groups[0], groups[1], 1);
        }
    });
    readShading(pass);
    pass.read(ids.diTiles, rg::Access::StorageRead, kCompute);
    pass.read(ids.signals[2], rg::Access::StorageRead, kCompute);
    pass.read(ids.signals[3], rg::Access::StorageRead, kCompute);
    ids.signals[5] = pass.write(ids.signals[5], rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareDirectReuse() {
    const bool blockersKnown = diHistoryValid && diHistoryInstances == instanceCount;
    const std::uint64_t pixels = std::uint64_t{allocExtent.width} * allocExtent.height;
    {
        const bool checkUncovered = blockersKnown && dynamicLighting;
        auto pass = addLightingPass("di_reuse", [this, checkUncovered, pixels](rg::PassContext& c) {
            const auto historyOut = device->bufferAddress(c.buffer(ids.diHistoryOut));
            const auto blockerOffset = pixels * sizeof(gpu::DiHistory);
            gpu::DiReuseParams params{.frame = frameAddress,
                                      .gbuffer = gbufferSlots(c),
                                      .signals = signalSlots(c),
                                      .spatial = diSpatial,
                                      .blockers = historyOut + blockerOffset,
                                      .reservoirs =
                                          device->bufferAddress(c.buffer(ids.diReservoirs)),
                                      .history = historyOut,
                                      .previousFrame = diHistoryFrame};
            if (checkUncovered) {
                params.motion = storageSlot(c, ids.motion);
                params.previousBlockers =
                    device->bufferAddress(c.buffer(ids.diHistoryIn)) + blockerOffset;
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
        if (ids.signals[6].isValid()) {
            ids.signals[6] = pass.write(ids.signals[6], rg::Access::StorageWrite, kCompute);
        }
        ids.diHistoryOut = pass.write(ids.diHistoryOut, rg::Access::StorageWrite, kCompute);
    }
    // Exported by declareIndirectLighting(), whose temporal reuse reads the surfaces.
}

} // namespace kagami::renderer
