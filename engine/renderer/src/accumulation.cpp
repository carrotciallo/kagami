// SPDX-License-Identifier: Apache-2.0
// Accumulation of the lighting output when the denoiser does not run: Converge and Mean
// accumulation and the temporal-mode running average (docs/prototype.md §3.2, docs/rendering.md
// §3.3).

#include "renderer_impl.hpp"

#include <cstdint>
#include <string_view>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
/// Temporal mode caps the history so lighting changes fade in within ~16 frames.
constexpr std::uint32_t kTemporalMaxSamples = 16;

} // namespace

void Renderer::Impl::declareAccumulation(const FrameDesc& frame) {
    const auto importHistory = [&](const HistoryTexture& h, std::string_view name) {
        return graph.importTexture(
            h.texture,
            rg::ImportDesc{.state = h.written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    ids.historyIn = importHistory(history[historyParity], "history_in");
    ids.historyOut = importHistory(history[1 - historyParity], "history_out");
    ids.distanceIn = importHistory(distance[historyParity], "distance_in");
    ids.distanceOut = importHistory(distance[1 - historyParity], "distance_out");
    const bool converge = frame.accumulation == Accumulation::Converge;
    const bool temporal = frame.accumulation == Accumulation::Temporal;
    switch (frame.accumulation) {
    case Accumulation::Temporal:
        accumulateMode.mode = gpu::kAccumulateTemporal;
        break;
    case Accumulation::Converge:
        accumulateMode.mode = gpu::kAccumulateConverge;
        break;
    case Accumulation::Mean:
        accumulateMode.mode = gpu::kAccumulateMean;
        break;
    }
    // A mode switch restarts the history (Mean starts its average there), not the reservoirs.
    accumulateMode.reset = frame.resetHistory || !history[historyParity].written ||
                                   frame.accumulation != lastAccumulation
                               ? 1U
                               : 0U;
    accumulateMode.maxSamples = temporal ? kTemporalMaxSamples : 0xFFFFFFFFU;
    spatialEnabled = temporal ? 1U : 0U;
    {
        auto pass = graph.addPass("accumulate", rhi::QueueType::Graphics,
                                  [this, converge](rg::PassContext& c) {
                                      gpu::AccumulateParams p = accumulateMode;
                                      p.frame = frameAddress;
                                      p.gbuffer = gbufferSlots(c);
                                      p.signals = signalSlots(c);
                                      p.reference = converge ? storageSlot(c, ids.direct) : 0;
                                      p.motion = storageSlot(c, ids.motion);
                                      p.historyIn = storageSlot(c, ids.historyIn);
                                      p.historyOut = storageSlot(c, ids.historyOut);
                                      p.distanceIn = storageSlot(c, ids.distanceIn);
                                      p.distanceOut = storageSlot(c, ids.distanceOut);
                                      c.commands().bindPipeline(pipelines.accumulate);
                                      c.commands().pushConstants(p);
                                      c.commands().dispatch(groups[0], groups[1], 1);
                                  });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        for (const rg::TextureId t : ids.gbuffer) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
        for (const rg::TextureId t : {ids.motion, ids.historyIn, ids.distanceIn}) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
        if (converge) {
            pass.read(ids.direct, rg::Access::StorageRead, kCompute);
        } else {
            for (const rg::TextureId t : ids.signals) {
                pass.read(t, rg::Access::StorageRead, kCompute);
            }
        }
        ids.historyOut = pass.write(ids.historyOut, rg::Access::StorageWrite, kCompute);
        ids.distanceOut = pass.write(ids.distanceOut, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass("spatial", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.spatial);
            c.commands().pushConstants(gpu::SpatialParams{.frame = frameAddress,
                                                          .gbuffer = gbufferSlots(c),
                                                          .history = storageSlot(c, ids.historyOut),
                                                          .output = storageSlot(c, ids.radiance),
                                                          .enabled = spatialEnabled});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        for (const rg::TextureId t : ids.gbuffer) {
            pass.read(t, rg::Access::StorageRead, kCompute);
        }
        pass.read(ids.historyOut, rg::Access::StorageRead, kCompute);
        readSky(pass);
        readFog(pass);
        ids.radiance = pass.write(ids.radiance, rg::Access::StorageWrite, kCompute);
    }
    for (const rg::TextureId t : {ids.historyIn, ids.historyOut, ids.distanceIn, ids.distanceOut}) {
        graph.exportTexture(t, kComputeRead);
    }
}

} // namespace kagami::renderer
