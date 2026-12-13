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

void Renderer::Impl::declareBloom(float intensity) {
    if (intensity <= 0.0F) {
        return;
    }
    // Level i is the native extent halved i + 1 times (rounded up). Levels hold f32: the sun's
    // radiance overflows f16.
    std::array<rg::TextureId, gpu::kBloomLevels> down{};
    std::array<gpu::UInt2, gpu::kBloomLevels> extents{};
    gpu::UInt2 extent{nativeExtent.width, nativeExtent.height};
    for (std::uint32_t i = 0; i < gpu::kBloomLevels; ++i) {
        extent = {(extent.x + 1U) / 2U, (extent.y + 1U) / 2U};
        extents.at(i) = extent;
        down.at(i) = graph.createTexture(
            rhi::TextureDesc{.width = extent.x,
                             .height = extent.y,
                             .format = rhi::Format::Rgba32Float,
                             .usage = rhi::TextureUsage::Storage,
                             .category = rhi::MemoryCategory::TransientTargets,
                             .debugName = "bloom_down"});
    }
    const gpu::UInt2 native{nativeExtent.width, nativeExtent.height};
    for (std::uint32_t i = 0; i < gpu::kBloomLevels; ++i) {
        const rg::TextureId source = i == 0 ? ids.output : down.at(i - 1);
        const gpu::UInt2 sourceExtent = i == 0 ? native : extents.at(i - 1);
        const rg::TextureId target = down.at(i);
        const gpu::UInt2 targetExtent = extents.at(i);
        auto pass = graph.addPass("bloom_down", rhi::QueueType::Graphics,
                                  [this, source, target, sourceExtent,
                                   targetExtent](rg::PassContext& c) {
                                      c.commands().bindPipeline(pipelines.bloomDown);
                                      c.commands().pushConstants(gpu::BloomParams{
                                          .source = storageSlot(c, source),
                                          .target = storageSlot(c, target),
                                          .sourceExtent = sourceExtent,
                                          .targetExtent = targetExtent});
                                      c.commands().dispatch(groupCount(targetExtent.x),
                                                            groupCount(targetExtent.y), 1);
                                  });
        pass.read(source, rg::Access::StorageRead, kCompute);
        down.at(i) = pass.write(target, rg::Access::StorageWrite, kCompute);
    }
    // up_i = down_i + bilinear(up_{i+1}), accumulated in place into down_i.
    for (std::uint32_t i = gpu::kBloomLevels - 1; i-- > 0;) {
        const rg::TextureId source = down.at(i + 1);
        const rg::TextureId target = down.at(i);
        const gpu::UInt2 sourceExtent = extents.at(i + 1);
        const gpu::UInt2 targetExtent = extents.at(i);
        auto pass = graph.addPass("bloom_up", rhi::QueueType::Graphics,
                                  [this, source, target, sourceExtent,
                                   targetExtent](rg::PassContext& c) {
                                      const std::uint32_t slot = storageSlot(c, target);
                                      c.commands().bindPipeline(pipelines.bloomUp);
                                      c.commands().pushConstants(gpu::BloomParams{
                                          .source = storageSlot(c, source),
                                          .target = slot,
                                          .added = slot,
                                          .sourceExtent = sourceExtent,
                                          .targetExtent = targetExtent});
                                      c.commands().dispatch(groupCount(targetExtent.x),
                                                            groupCount(targetExtent.y), 1);
                                  });
        pass.read(source, rg::Access::StorageRead, kCompute);
        down.at(i) = pass.write(target, rg::Access::StorageWrite, kCompute);
    }
    const rg::TextureId bloom = down.at(0);
    const gpu::UInt2 bloomExtent = extents.at(0);
    auto pass = graph.addPass(
        "bloom_composite", rhi::QueueType::Graphics,
        [this, bloom, bloomExtent, native, intensity](rg::PassContext& c) {
            const std::uint32_t slot = storageSlot(c, ids.output);
            c.commands().bindPipeline(pipelines.bloomComposite);
            c.commands().pushConstants(gpu::BloomParams{.source = storageSlot(c, bloom),
                                                        .target = slot,
                                                        .added = slot,
                                                        .sourceExtent = bloomExtent,
                                                        .targetExtent = native,
                                                        .intensity = intensity});
            c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
        });
    pass.read(bloom, rg::Access::StorageRead, kCompute);
    ids.output = pass.write(ids.output, rg::Access::StorageWrite, kCompute);
}

} // namespace kagami::renderer
