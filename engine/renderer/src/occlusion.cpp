// SPDX-License-Identifier: Apache-2.0
// Two-phase Hi-Z occlusion culling (docs/geometry.md §4.2): persistent visibility words keyed by
// entity, the Hi-Z pyramid of the phase-1 depth (shaders/hiz.slang), the phase-2 instance_cull
// and VisBuffer pass, and the drawn-meshlet statistic. Phase 1 is cull.cpp's instance_cull and
// frame.cpp's visbuffer pass.

#include "renderer_impl.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
/// Levels hiz_tiles writes per tile; hiz_top writes the rest.
constexpr std::uint32_t kTileLevels = 6;
/// The range table restarts once its allocation exceeds twice the live words by this much.
constexpr std::uint32_t kCompactionSlack = 1U << 16U;
constexpr std::uint32_t kMinVisibilityWords = 1U << 16U;

struct HizLayout {
    gpu::UInt2 extent;
    std::uint32_t levels = 1;
    std::uint64_t texels = 0;
};

[[nodiscard]] HizLayout hizLayout(platform::Extent depth) {
    HizLayout layout{.extent = {.x = (depth.width + 1) / 2, .y = (depth.height + 1) / 2}};
    gpu::UInt2 e = layout.extent;
    layout.texels = std::uint64_t{e.x} * e.y;
    while (e.x > 1 || e.y > 1) {
        e = {.x = std::max((e.x + 1) / 2, 1U), .y = std::max((e.y + 1) / 2, 1U)};
        layout.texels += std::uint64_t{e.x} * e.y;
        ++layout.levels;
    }
    return layout;
}

} // namespace

Result<void> Renderer::Impl::prepareCulling(const FrameDesc& frame) {
    // docs/geometry.md §4.3: pixels per meter at 1 m over the threshold. The reference draws
    // level 0, the geometry its rays see.
    const bool lod = frame.lodPixels > 0.0F && frame.accumulation != Accumulation::Converge;
    lodScale = lod ? static_cast<float>(geometryExtent().height) /
                         (2.0F * std::tan(0.5F * equivalentFov(frame.camera)) * frame.lodPixels)
                   : 0.0F;
    OcclusionState& o = occlusion;
    o.active = frame.occlusionCulling && visCullItems != 0;
    // Compaction: once most allocated words belong to instances gone since, start a fresh table.
    if (o.end > (2 * o.frameWords) + kCompactionSlack) {
        o.ranges.clear();
        o.end = 0;
        o.cleared = false;
    }
    // An entity's instances keep their ranges while they stay adjacent and in order.
    o.occurrences.resize(frame.instances.size());
    for (std::size_t i = 0; i < frame.instances.size(); ++i) {
        const bool repeat = i != 0 && frame.instances[i].entity == frame.instances[i - 1].entity;
        o.occurrences[i] = repeat ? o.occurrences[i - 1] + 1 : 0;
    }
    o.frameWords = 0;
    for (gpu::CullItem& item : std::span(scratchCullItems).first(visCullItems)) {
        const InstanceDesc& desc = frame.instances[item.instance];
        // gatherInstances already counted one instance word and one per task item.
        const std::uint32_t words = item.visibility;
        VisibilityRange& range =
            o.ranges[(std::uint64_t{desc.entity} << 32U) | o.occurrences[item.instance]];
        if (range.words != words) { // new, or its mesh changed
            range = {.base = o.end, .words = words};
            o.end += words;
        }
        item.visibility = range.base;
        o.frameWords += words;
    }
    if (o.end <= o.capacity) {
        return {};
    }
    const std::uint32_t capacity = std::max(o.end + (o.end / 2), kMinVisibilityWords);
    auto buffer = device->createBuffer(
        rhi::BufferDesc{.size = std::uint64_t{capacity} * sizeof(std::uint32_t),
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst,
                        .category = rhi::MemoryCategory::Geometry,
                        .debugName = "visibility_words"});
    if (!buffer) {
        return std::unexpected(buffer.error());
    }
    device->destroyBuffer(o.visibility); // retired once the frames in flight are done
    o.visibility = *buffer;
    o.capacity = capacity;
    o.cleared = false;
    return {};
}

Result<void> Renderer::Impl::beginCullStats(FrameSlot& slot) {
    if (slot.cullStatsWritten) {
        std::memcpy(&occlusion.drawnMeshlets, device->mappedBytes(slot.cullStats).data(),
                    sizeof(occlusion.drawnMeshlets));
        return {};
    }
    if (slot.cullStats.isValid()) {
        return {};
    }
    auto stats = device->createBuffer(rhi::BufferDesc{.size = sizeof(std::uint32_t),
                                                      .usage = rhi::BufferUsage::TransferDst,
                                                      .location = rhi::MemoryLocation::Readback,
                                                      .category = rhi::MemoryCategory::Staging,
                                                      .debugName = "cull_stats"});
    if (!stats) {
        return std::unexpected(stats.error());
    }
    slot.cullStats = *stats;
    return {};
}

gpu::OcclusionParams Renderer::Impl::occlusionParams(rg::PassContext& c,
                                                     std::uint32_t phase) const {
    if (phase == gpu::kCullFrustum) {
        return {.visibility = 0, .hiz = 0, .hizExtent = {}, .hizLevels = 0, .phase = phase};
    }
    const HizLayout layout = hizLayout(geometryExtent());
    return {.visibility = device->bufferAddress(c.buffer(ids.visibilityWords)),
            .hiz = phase == gpu::kCullPhase2 ? device->bufferAddress(c.buffer(ids.hiz)) : 0,
            .hizExtent = layout.extent,
            .hizLevels = layout.levels,
            .phase = phase};
}

void Renderer::Impl::declareVisibility() {
    ids.visibilityWords = graph.importBuffer(
        occlusion.visibility,
        rg::ImportDesc{.state = occlusion.cleared ? kComputeRead : rg::ResourceState{},
                       .name = "visibility_words"});
    if (occlusion.cleared) {
        return;
    }
    // Any contents are correct (phase 2 draws whatever phase 1 missed); zero starts every
    // instance in phase 2.
    auto pass =
        graph.addPass("visibility_clear", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            c.commands().fillBuffer(c.buffer(ids.visibilityWords), 0,
                                    std::uint64_t{occlusion.capacity} * sizeof(std::uint32_t), 0);
        });
    ids.visibilityWords = pass.write(ids.visibilityWords, rg::Access::TransferDst);
}

void Renderer::Impl::declareOcclusionPhase2() {
    const VisTarget target = geometryTarget();
    // hiz_top reduces level 5 in one workgroup: at most kHizTopTexels a side.
    KAGAMI_ASSERT(target.extent.width <= gpu::kHizTopTexels * 2 * gpu::kHizTile &&
                      target.extent.height <= gpu::kHizTopTexels * 2 * gpu::kHizTile,
                  "extent beyond the Hi-Z build's limit");
    const HizLayout layout = hizLayout(target.extent);
    // Sized for the allocated extent, so that dynamic resolution keeps the graph's allocations.
    ids.hiz = graph.createBuffer(rhi::BufferDesc{
        .size = hizLayout(nativeSurfaces ? nativeExtent : allocExtent).texels * sizeof(float),
        .usage = rhi::BufferUsage::Storage,
        .category = rhi::MemoryCategory::TransientTargets,
        .debugName = "hiz"});
    // hiz_top reads only the pyramid: its depth slot stays 0.
    const auto hizParams = [this](rg::PassContext& c) {
        const platform::Extent extent = geometryExtent();
        const HizLayout layout = hizLayout(extent);
        return gpu::HizParams{.hiz = device->bufferAddress(c.buffer(ids.hiz)),
                              .depth = 0,
                              .extent = {.x = extent.width, .y = extent.height},
                              .hizExtent = layout.extent,
                              .hizLevels = layout.levels};
    };
    {
        auto pass = graph.addPass(
            "hiz_tiles", rhi::QueueType::Graphics,
            [this, layout, hizParams, depth = *target.depth](rg::PassContext& c) {
                gpu::HizParams params = hizParams(c);
                params.depth = c.device().sampledIndex(c.texture(depth));
                c.commands().bindPipeline(pipelines.hizTiles);
                c.commands().pushConstants(params);
                c.commands().dispatch((layout.extent.x + gpu::kHizTile - 1) / gpu::kHizTile,
                                      (layout.extent.y + gpu::kHizTile - 1) / gpu::kHizTile, 1);
            });
        pass.read(*target.depth, rg::Access::SampledRead, kCompute);
        ids.hiz = pass.write(ids.hiz, rg::Access::StorageWrite, kCompute);
    }
    if (layout.levels > kTileLevels) {
        auto pass = graph.addPass("hiz_top", rhi::QueueType::Graphics,
                                  [this, hizParams](rg::PassContext& c) {
                                      c.commands().bindPipeline(pipelines.hizTop);
                                      c.commands().pushConstants(hizParams(c));
                                      c.commands().dispatch(1, 1, 1);
                                  });
        ids.hiz = pass.write(ids.hiz, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass(
            "instance_cull_late", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.instanceCull);
                c.commands().pushConstants(
                    gpu::InstanceCullParams{.frame = geometryAddress(),
                                            .items = frameAddress + scene.cullItems,
                                            .slots = device->bufferAddress(c.buffer(ids.drawSlots)),
                                            .itemCount = visCullItems,
                                            .slotOffset = drawSlotCount,
                                            .taskOffset = taskCapacity,
                                            .lodScale = lodScale,
                                            .occlusion = occlusionParams(c, gpu::kCullPhase2)});
                c.commands().dispatch((visCullItems + 63) / 64, 1, 1);
            });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        pass.read(ids.hiz, rg::Access::StorageRead, kCompute);
        ids.visibilityWords = pass.write(ids.visibilityWords, rg::Access::StorageWrite, kCompute);
        ids.drawSlots = pass.write(ids.drawSlots, rg::Access::StorageWrite, kCompute);
        ids.tasks = pass.write(ids.tasks, rg::Access::StorageWrite, kCompute);
    }
    declareMeshletCull("meshlet_cull_late", gpu::kCullPhase2);
    declareVisBuffer("visbuffer_late", target, false, true);
    graph.exportBuffer(ids.visibilityWords, kComputeRead);
}

void Renderer::Impl::declareCullStats(FrameSlot& slot) {
    rg::BufferId stats = graph.importBuffer(slot.cullStats, rg::ImportDesc{.name = "cull_stats"});
    auto pass =
        graph.addPass("cull_stats", rhi::QueueType::Graphics, [this, stats](rg::PassContext& c) {
            c.commands().copyBuffer(c.buffer(ids.drawnMeshlets), 0, c.buffer(stats), 0,
                                    sizeof(std::uint32_t));
        });
    pass.read(ids.drawnMeshlets, rg::Access::TransferSrc);
    stats = pass.write(stats, rg::Access::TransferDst);
    graph.exportBuffer(stats, rg::ResourceState{.access = rg::Access::HostRead});
}

} // namespace kagami::renderer
