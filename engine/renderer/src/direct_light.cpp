// SPDX-License-Identifier: Apache-2.0
// Direct light (docs/rendering.md §4.2): di_presample fills the receiver-independent light tiles,
// and direct_light lights every pixel from them, the sun and the sky.

#include "renderer_impl.hpp"

#include <cstdint>

namespace kagami::renderer {

namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;

} // namespace

void Renderer::Impl::declareLightTiles() {
    ids.diTiles = graph.createBuffer(rhi::BufferDesc{
        .size = std::uint64_t{gpu::kDiTileCount} * gpu::kDiTileSize * sizeof(gpu::DiTileSample),
        .usage = rhi::BufferUsage::Storage,
        .category = rhi::MemoryCategory::TransientTargets,
        .debugName = "di_tiles"});
    auto pass = graph.addPass("di_presample", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
        c.commands().bindPipeline(pipelines.diPresample);
        c.commands().pushConstants(gpu::DiPresampleParams{
            .frame = frameAddress, .tiles = device->bufferAddress(c.buffer(ids.diTiles))});
        c.commands().dispatch((gpu::kDiTileCount * gpu::kDiTileSize) / 64, 1, 1);
    });
    readShading(pass);
    ids.diTiles = pass.write(ids.diTiles, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareDirectLight() {
    auto pass = graph.addPass("direct_light", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
        const gpu::DirectLightParams params{.frame = frameAddress,
                                            .tiles = device->bufferAddress(c.buffer(ids.diTiles)),
                                            .gbuffer = gbufferSlots(c),
                                            .signals = signalSlots(c)};
        // Each pixel belongs to one of them.
        for (const auto pipeline : {lighting.directLight, lighting.directLightSmooth}) {
            c.commands().bindPipeline(pipeline);
            c.commands().pushConstants(params);
            c.commands().dispatch(groups[0], groups[1], 1);
        }
    });
    readShading(pass);
    pass.read(ids.diTiles, rg::Access::StorageRead, kCompute);
    readAlbedos(pass);
    ids.signals.direct = pass.write(ids.signals.direct, rg::Access::StorageWrite, kCompute);
}

} // namespace kagami::renderer
