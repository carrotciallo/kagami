// SPDX-License-Identifier: Apache-2.0
// Non-lighting post-processing on the native scene radiance, before the DRT (docs/rendering.md
// §11, Charter §10.1).

#include "renderer_impl.hpp"

#include <kagami/shader_lib/passes.hpp>

#include <array>
#include <cstdint>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;

[[nodiscard]] std::uint32_t groupCount(std::uint32_t size) {
    return (size + 7U) / 8U;
}

} // namespace

void Renderer::Impl::declarePost(float bloom, float flare) {
    if (bloom <= 0.0F && flare <= 0.0F) {
        return;
    }
    // Level i is the native extent halved i + 1 times (rounded up). Levels hold f32: the sun's
    // radiance overflows f16. Flare alone needs levels 0 and 1.
    const std::uint32_t levels = bloom > 0.0F ? gpu::kBloomLevels : 2U;
    std::array<rg::TextureId, gpu::kBloomLevels> down{};
    std::array<gpu::UInt2, gpu::kBloomLevels> extents{};
    gpu::UInt2 extent{nativeExtent.width, nativeExtent.height};
    for (std::uint32_t i = 0; i < levels; ++i) {
        extent = {(extent.x + 1U) / 2U, (extent.y + 1U) / 2U};
        extents.at(i) = extent;
        down.at(i) =
            graph.createTexture(rhi::TextureDesc{.width = extent.x,
                                                 .height = extent.y,
                                                 .format = rhi::Format::Rgba32Float,
                                                 .usage = rhi::TextureUsage::Storage,
                                                 .category = rhi::MemoryCategory::TransientTargets,
                                                 .debugName = "bloom_down"});
    }
    const gpu::UInt2 native{nativeExtent.width, nativeExtent.height};
    for (std::uint32_t i = 0; i < levels; ++i) {
        const rg::TextureId source = i == 0 ? ids.output : down.at(i - 1);
        const gpu::UInt2 sourceExtent = i == 0 ? native : extents.at(i - 1);
        const rg::TextureId target = down.at(i);
        const gpu::UInt2 targetExtent = extents.at(i);
        auto pass = graph.addPass(
            "bloom_down", rhi::QueueType::Graphics,
            [this, source, target, sourceExtent, targetExtent](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.bloomDown);
                c.commands().pushConstants(gpu::BloomParams{.source = storageSlot(c, source),
                                                            .target = storageSlot(c, target),
                                                            .sourceExtent = sourceExtent,
                                                            .targetExtent = targetExtent});
                c.commands().dispatch(groupCount(targetExtent.x), groupCount(targetExtent.y), 1);
            });
        pass.read(source, rg::Access::StorageRead, kCompute);
        down.at(i) = pass.write(target, rg::Access::StorageWrite, kCompute);
    }
    if (flare > 0.0F) {
        // Before bloom_up overwrites level 1 with its sum.
        const rg::TextureId ghosts = down.at(1);
        const gpu::UInt2 ghostExtent = extents.at(1);
        auto pass = graph.addPass("flare", rhi::QueueType::Graphics,
                                  [this, ghosts, ghostExtent, native, flare](rg::PassContext& c) {
                                      const std::uint32_t slot = storageSlot(c, ids.output);
                                      c.commands().bindPipeline(pipelines.flare);
                                      c.commands().pushConstants(
                                          gpu::BloomParams{.source = storageSlot(c, ghosts),
                                                           .target = slot,
                                                           .added = slot,
                                                           .sourceExtent = ghostExtent,
                                                           .targetExtent = native,
                                                           .intensity = flare});
                                      c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
                                  });
        pass.read(ghosts, rg::Access::StorageRead, kCompute);
        ids.output = pass.write(ids.output, rg::Access::StorageWrite, kCompute);
    }
    if (bloom <= 0.0F) {
        return;
    }
    // up_i = down_i + bilinear(up_{i+1}), accumulated in place into down_i.
    for (std::uint32_t i = gpu::kBloomLevels - 1; i-- > 0;) {
        const rg::TextureId source = down.at(i + 1);
        const rg::TextureId target = down.at(i);
        const gpu::UInt2 sourceExtent = extents.at(i + 1);
        const gpu::UInt2 targetExtent = extents.at(i);
        auto pass = graph.addPass(
            "bloom_up", rhi::QueueType::Graphics,
            [this, source, target, sourceExtent, targetExtent](rg::PassContext& c) {
                const std::uint32_t slot = storageSlot(c, target);
                c.commands().bindPipeline(pipelines.bloomUp);
                c.commands().pushConstants(gpu::BloomParams{.source = storageSlot(c, source),
                                                            .target = slot,
                                                            .added = slot,
                                                            .sourceExtent = sourceExtent,
                                                            .targetExtent = targetExtent});
                c.commands().dispatch(groupCount(targetExtent.x), groupCount(targetExtent.y), 1);
            });
        pass.read(source, rg::Access::StorageRead, kCompute);
        down.at(i) = pass.write(target, rg::Access::StorageWrite, kCompute);
    }
    const rg::TextureId sum = down.at(0);
    const gpu::UInt2 sumExtent = extents.at(0);
    auto pass =
        graph.addPass("bloom_composite", rhi::QueueType::Graphics,
                      [this, sum, sumExtent, native, bloom](rg::PassContext& c) {
                          const std::uint32_t slot = storageSlot(c, ids.output);
                          c.commands().bindPipeline(pipelines.bloomComposite);
                          c.commands().pushConstants(gpu::BloomParams{.source = storageSlot(c, sum),
                                                                      .target = slot,
                                                                      .added = slot,
                                                                      .sourceExtent = sumExtent,
                                                                      .targetExtent = native,
                                                                      .intensity = bloom});
                          c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
                      });
    pass.read(sum, rg::Access::StorageRead, kCompute);
    ids.output = pass.write(ids.output, rg::Access::StorageWrite, kCompute);
}

} // namespace kagami::renderer
