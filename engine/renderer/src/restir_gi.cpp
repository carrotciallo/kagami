// SPDX-License-Identifier: Apache-2.0
// Indirect lighting passes (docs/rendering.md §5): cache_update and cache_resolve train the
// world-space radiance cache; gi_trace (initial samples and temporal reuse) and gi_reuse (spatial
// reuse and shading) run ReSTIR GI; spec_trace adds glossy and mirror reflections. The cache
// persists across frames, and the final GI reservoirs persist in a ping-pong buffer pair for the
// next frame's temporal reuse.

#include "renderer_impl.hpp"

#include <cstdint>
#include <string_view>

namespace kagami::renderer {

namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
constexpr std::uint64_t kCacheTableBytes = std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheSlot);
constexpr std::uint64_t kCacheStagingBytes =
    std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheStaging);

} // namespace

Result<void> Renderer::Impl::ensureRadianceCache() {
    if (radianceCache.isValid()) {
        return {};
    }
    const auto create = [&](std::uint64_t size, std::string_view name) {
        return device->createBuffer(
            rhi::BufferDesc{.size = size,
                            .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst,
                            .category = rhi::MemoryCategory::TransientTargets,
                            .debugName = name});
    };
    auto table = create(kCacheTableBytes, "radiance_cache");
    if (!table) {
        return std::unexpected(table.error());
    }
    radianceCache = *table;
    auto staging = create(kCacheStagingBytes, "radiance_cache_staging");
    if (!staging) {
        return std::unexpected(staging.error());
    }
    cacheStaging = *staging;
    cacheWritten = false;
    return {};
}

void Renderer::Impl::declareIndirectLighting() {
    const auto import = [&](rhi::BufferHandle buffer, bool written, std::string_view name) {
        return graph.importBuffer(
            buffer, rg::ImportDesc{.state = written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    ids.radianceCache = import(radianceCache, cacheWritten, "radiance_cache");
    ids.cacheStaging = import(cacheStaging, cacheWritten, "radiance_cache_staging");
    ids.giHistoryIn = import(giHistory[historyParity].buffer, giHistory[historyParity].written,
                             "gi_history_in");
    ids.giHistoryOut = import(giHistory[1 - historyParity].buffer,
                              giHistory[1 - historyParity].written, "gi_history_out");
    const std::uint64_t pixels = std::uint64_t{frameExtent.width} * frameExtent.height;
    ids.giReservoirs =
        graph.createBuffer(rhi::BufferDesc{.size = pixels * sizeof(gpu::GiReservoir),
                                           .usage = rhi::BufferUsage::Storage,
                                           .category = rhi::MemoryCategory::TransientTargets,
                                           .debugName = "gi_reservoirs"});
    if (clearCache || !cacheWritten) {
        // A new cache, or a scene, camera or light commit: start from empty slots.
        const bool clearStaging = !cacheWritten;
        auto pass = graph.addPass("cache_clear", rhi::QueueType::Graphics,
                                  [this, clearStaging](rg::PassContext& c) {
                                      c.commands().fillBuffer(c.buffer(ids.radianceCache), 0,
                                                              kCacheTableBytes, 0);
                                      if (clearStaging) {
                                          c.commands().fillBuffer(c.buffer(ids.cacheStaging), 0,
                                                                  kCacheStagingBytes, 0);
                                      }
                                  });
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::TransferDst);
        if (clearStaging) {
            ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::TransferDst);
        }
    }
    {
        auto pass =
            graph.addPass("cache_update", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.cacheUpdate);
                c.commands().pushConstants(gpu::CacheUpdateParams{
                    .frame = frameAddress,
                    .gbuffer = gbufferSlots(c),
                    .staging = device->bufferAddress(c.buffer(ids.cacheStaging))});
                // One training path per 4x4 tile, 8x8 tiles per workgroup.
                c.commands().dispatch((frameExtent.width + 31) / 32, (frameExtent.height + 31) / 32,
                                      1);
            });
        readShading(pass);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass =
            graph.addPass("cache_resolve", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.cacheResolve);
                c.commands().pushConstants(gpu::CacheResolveParams{
                    .frame = frameAddress,
                    .staging = device->bufferAddress(c.buffer(ids.cacheStaging))});
                c.commands().dispatch(gpu::kCacheSlots / 64, 1, 1);
            });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass("gi_trace", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.giTrace);
            c.commands().pushConstants(gpu::GiTraceParams{
                .frame = frameAddress,
                .gbuffer = gbufferSlots(c),
                .indirect = storageSlot(c, ids.indirect),
                .motion = storageSlot(c, ids.motion),
                .temporal = giTemporal,
                .history = device->bufferAddress(c.buffer(ids.giHistoryIn)),
                .surfaces = device->bufferAddress(c.buffer(ids.diHistoryIn)),
                .reservoirs = device->bufferAddress(c.buffer(ids.giReservoirs))});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
        readShading(pass);
        pass.read(ids.motion, rg::Access::StorageRead, kCompute);
        pass.read(ids.giHistoryIn, rg::Access::StorageRead, kCompute);
        pass.read(ids.diHistoryIn, rg::Access::StorageRead, kCompute);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        ids.giReservoirs = pass.write(ids.giReservoirs, rg::Access::StorageWrite, kCompute);
        ids.indirect = pass.write(ids.indirect, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass("gi_reuse", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.giReuse);
            c.commands().pushConstants(gpu::GiReuseParams{
                .frame = frameAddress,
                .gbuffer = gbufferSlots(c),
                .indirect = storageSlot(c, ids.indirect),
                .reservoirs = device->bufferAddress(c.buffer(ids.giReservoirs)),
                .history = device->bufferAddress(c.buffer(ids.giHistoryOut))});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
        readShading(pass);
        pass.read(ids.giReservoirs, rg::Access::StorageRead, kCompute);
        ids.indirect = pass.write(ids.indirect, rg::Access::StorageWrite, kCompute);
        ids.giHistoryOut = pass.write(ids.giHistoryOut, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass =
            graph.addPass("spec_trace", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.specTrace);
                c.commands().pushConstants(
                    gpu::SpecTraceParams{.frame = frameAddress,
                                         .gbuffer = gbufferSlots(c),
                                         .indirect = storageSlot(c, ids.indirect)});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readShading(pass);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        ids.indirect = pass.write(ids.indirect, rg::Access::StorageWrite, kCompute);
    }
    for (const rg::BufferId b : {ids.radianceCache, ids.cacheStaging, ids.giHistoryIn,
                                 ids.giHistoryOut, ids.diHistoryIn, ids.diHistoryOut}) {
        graph.exportBuffer(b, kComputeRead);
    }
}

} // namespace kagami::renderer
