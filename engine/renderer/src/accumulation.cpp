// SPDX-License-Identifier: Apache-2.0
// Accumulation of the scene radiance where no network reconstructs it: Converge and Mean frames
// (docs/rendering.md §3.3).

#include "history_textures.hpp"

#include <string_view>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};

} // namespace

Result<void> Renderer::Impl::ensureAccumulation(platform::Extent extent) {
    if (history[0].texture.isValid()) {
        return {};
    }
    auto next = allocateHistoryTextures<2>(*device, [&](std::size_t) {
        return rhi::TextureDesc{.width = extent.width,
                                .height = extent.height,
                                .format = rhi::Format::Rgba32Float,
                                // TransferSrc: Readback::Accumulated.
                                .usage =
                                    rhi::TextureUsage::Storage | rhi::TextureUsage::TransferSrc,
                                .category = rhi::MemoryCategory::TransientTargets,
                                .debugName = "history"};
    });
    if (!next) {
        return std::unexpected(next.error());
    }
    history = *next;
    return {};
}

void Renderer::Impl::declareAccumulation(const FrameDesc& frame) {
    const auto importHistory = [&](const HistoryTexture& h, std::string_view name) {
        return graph.importTexture(
            h.texture,
            rg::ImportDesc{.state = h.written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    ids.historyIn = importHistory(history[historyParity], "history_in");
    ids.historyOut = importHistory(history[1 - historyParity], "history_out");
    // A mode switch restarts the history.
    const bool reset = frame.resetHistory || !history[historyParity].written ||
                       frame.accumulation != lastAccumulation;
    // The reference path tracer leaves out aerial perspective; light_compose has added it already.
    const bool reference = frame.accumulation == Accumulation::Converge;
    auto pass = graph.addPass(
        "accumulate", rhi::QueueType::Graphics, [this, reset, reference](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.accumulate);
            c.commands().pushConstants(gpu::AccumulateParams{
                .frame = frameAddress,
                .radiance = storageSlot(c, ids.radiance),
                .historyIn = storageSlot(c, ids.historyIn),
                .historyOut = storageSlot(c, ids.historyOut),
                .reset = reset ? 1U : 0U,
                .position = reference ? storageSlot(c, ids.gbuffer[0]) : gpu::kNoSignal});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    pass.read(ids.historyIn, rg::Access::StorageRead, kCompute);
    if (reference) {
        pass.read(ids.gbuffer[0], rg::Access::StorageRead, kCompute);
        readSky(pass);
    }
    ids.historyOut = pass.write(ids.historyOut, rg::Access::StorageWrite, kCompute);
    ids.radiance = pass.write(ids.radiance, rg::Access::StorageWrite, kCompute);
    for (const rg::TextureId t : {ids.historyIn, ids.historyOut}) {
        graph.exportTexture(t, kComputeRead);
    }
}

} // namespace kagami::renderer
