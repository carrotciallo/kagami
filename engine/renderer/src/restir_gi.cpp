// SPDX-License-Identifier: Apache-2.0
// Indirect lighting passes (docs/rendering.md §5): cache_update and cache_resolve train the
// world-space radiance cache; gi_trace (initial samples and temporal reuse) and gi_reuse (spatial
// reuse and shading) run ReSTIR GI, per pixel or, at a sparse GiRate, per cell with gi_upsample
// shading every pixel (§5.2.1); spec_trace adds glossy and mirror reflections, and subsurface
// replaces the diffuse light of subsurface pixels (§14). The cache
// persists across frames, and the final GI reservoirs persist in a ping-pong buffer pair for the
// next frame's temporal reuse.

#include "renderer_impl.hpp"

#include <array>
#include <cstdint>
#include <string_view>

namespace kagami::renderer {

namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
constexpr std::uint64_t kCacheTableBytes = std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheSlot);
constexpr std::uint64_t kCacheStagingBytes =
    std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheStaging);

// gi_trace and gi_reuse launch 8x4 threads, over pixels or sparse cells.
constexpr std::array<std::uint32_t, 2> giDispatch(std::uint32_t width, std::uint32_t height) {
    return {(width + 7) / 8, (height + 3) / 4};
}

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
    auto staging = create(kCacheStagingBytes, "radiance_cache_staging");
    if (!staging) {
        device->destroyBuffer(*table);
        return std::unexpected(staging.error());
    }
    radianceCache = *table;
    cacheStaging = *staging;
    cacheWritten = false;
    return {};
}

// The gi_trace_glass queue of `entries` pixels or cells, reset to no entries and no groups.
void Renderer::Impl::declareGlassQueue(std::uint64_t entries) {
    ids.giGlassArgs = graph.createBuffer(
        rhi::BufferDesc{.size = 3 * sizeof(std::uint32_t),
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect |
                                 rhi::BufferUsage::TransferDst,
                        .category = rhi::MemoryCategory::TransientTargets,
                        .debugName = "gi_glass_args"});
    ids.giGlassQueue = graph.createBuffer(
        rhi::BufferDesc{.size = (1 + entries) * sizeof(std::uint32_t),
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst,
                        .category = rhi::MemoryCategory::TransientTargets,
                        .debugName = "gi_glass_queue"});
    auto pass =
        graph.addPass("gi_glass_reset", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
            c.commands().fillBuffer(c.buffer(ids.giGlassArgs), 0, sizeof(std::uint32_t), 0);
            c.commands().fillBuffer(c.buffer(ids.giGlassArgs), sizeof(std::uint32_t),
                                    2 * sizeof(std::uint32_t), 1);
            c.commands().fillBuffer(c.buffer(ids.giGlassQueue), 0, sizeof(std::uint32_t), 0);
        });
    ids.giGlassArgs = pass.write(ids.giGlassArgs, rg::Access::TransferDst);
    ids.giGlassQueue = pass.write(ids.giGlassQueue, rg::Access::TransferDst);
}

// With transmissive instances, gi_trace runs the opaque kernel and queues the pixels whose ray
// hits a dielectric; gi_trace_glass follows those through the interfaces (§5.2). The glass
// kernel's registers would otherwise cost every pixel of the frame.
void Renderer::Impl::declareGiFull() {
    const auto giGroups = giDispatch(frameExtent.width, frameExtent.height);
    const bool glass = lighting.giTraceGlass.isValid();
    if (glass) {
        declareGlassQueue(std::uint64_t{allocExtent.width} * allocExtent.height);
    }
    const auto params = [this, glass](rg::PassContext& c) {
        return gpu::GiTraceParams{
            .frame = frameAddress,
            .gbuffer = gbufferSlots(c),
            .signals = signalSlots(c),
            .motion = storageSlot(c, ids.motion),
            .temporal = giTemporal,
            .history = device->bufferAddress(c.buffer(ids.giHistoryIn)),
            .surfaces = device->bufferAddress(c.buffer(ids.diHistoryIn)),
            .reservoirs = device->bufferAddress(c.buffer(ids.giReservoirs)),
            .glassArgs = glass ? device->bufferAddress(c.buffer(ids.giGlassArgs)) : 0,
            .glassQueue = glass ? device->bufferAddress(c.buffer(ids.giGlassQueue)) : 0};
    };
    const auto declareTrace = [&](rg::PassBuilder& pass) {
        readShading(pass);
        readFog(pass);
        pass.read(ids.motion, rg::Access::StorageRead, kCompute);
        pass.read(ids.giHistoryIn, rg::Access::StorageRead, kCompute);
        pass.read(ids.diHistoryIn, rg::Access::StorageRead, kCompute);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        ids.giReservoirs = pass.write(ids.giReservoirs, rg::Access::StorageWrite, kCompute);
        addToSignals(pass);
    };
    {
        auto pass = graph.addPass("gi_trace", rhi::QueueType::Graphics,
                                  [this, giGroups, params](rg::PassContext& c) {
                                      c.commands().bindPipeline(lighting.giTrace);
                                      c.commands().pushConstants(params(c));
                                      c.commands().dispatch(giGroups[0], giGroups[1], 1);
                                  });
        declareTrace(pass);
        if (glass) {
            ids.giGlassArgs = pass.write(ids.giGlassArgs, rg::Access::StorageWrite, kCompute);
            ids.giGlassQueue = pass.write(ids.giGlassQueue, rg::Access::StorageWrite, kCompute);
        }
    }
    if (glass) {
        auto pass = graph.addPass("gi_trace_glass", rhi::QueueType::Graphics,
                                  [this, params](rg::PassContext& c) {
                                      c.commands().bindPipeline(lighting.giTraceGlass);
                                      c.commands().pushConstants(params(c));
                                      c.commands().dispatchIndirect(c.buffer(ids.giGlassArgs), 0);
                                  });
        declareTrace(pass);
        pass.read(ids.giGlassArgs, rg::Access::IndirectRead);
        pass.read(ids.giGlassQueue, rg::Access::StorageRead, kCompute);
    }
    {
        auto pass = graph.addPass(
            "gi_reuse", rhi::QueueType::Graphics, [this, giGroups](rg::PassContext& c) {
                c.commands().bindPipeline(lighting.giReuse);
                c.commands().pushConstants(gpu::GiReuseParams{
                    .frame = frameAddress,
                    .gbuffer = gbufferSlots(c),
                    .signals = signalSlots(c),
                    .reservoirs = device->bufferAddress(c.buffer(ids.giReservoirs)),
                    .history = device->bufferAddress(c.buffer(ids.giHistoryOut))});
                c.commands().dispatch(giGroups[0], giGroups[1], 1);
            });
        readShading(pass);
        readFog(pass);
        pass.read(ids.giReservoirs, rg::Access::StorageRead, kCompute);
        addToSignals(pass);
        ids.giHistoryOut = pass.write(ids.giHistoryOut, rg::Access::StorageWrite, kCompute);
    }
}

// §5.2.1: gi_trace and gi_reuse run once per cell at its receiver pixel; gi_upsample shades every
// pixel from the cells around it.
void Renderer::Impl::declareGiSparse() {
    const gpu::UInt2 block{2, giRate == GiRate::Quarter ? 2U : 1U};
    const auto cellsOf = [&](platform::Extent e) {
        return std::array<std::uint32_t, 2>{(e.width + block.x - 1) / block.x,
                                            (e.height + block.y - 1) / block.y};
    };
    const std::array<std::uint32_t, 2> allocCells = cellsOf(allocExtent);
    ids.giMisses = graph.createBuffer(
        rhi::BufferDesc{.size = std::uint64_t{allocCells[0]} * allocCells[1] * sizeof(gpu::GiMiss),
                        .usage = rhi::BufferUsage::Storage,
                        .category = rhi::MemoryCategory::TransientTargets,
                        .debugName = "gi_misses"});
    const std::array<std::uint32_t, 2> cells = cellsOf(frameExtent);
    const auto cellGroups = giDispatch(cells[0], cells[1]);
    const bool glass = lighting.giTraceGlass.isValid();
    if (glass) {
        declareGlassQueue(std::uint64_t{allocCells[0]} * allocCells[1]);
    }
    // `queue`: the gi_trace passes, which use the glass queue.
    const auto params = [this, block](rg::PassContext& c, rg::BufferId reservoirHistory,
                                      bool queue) {
        return gpu::GiSparseParams{
            .frame = frameAddress,
            .gbuffer = gbufferSlots(c),
            .signals = signalSlots(c),
            .motion = storageSlot(c, ids.motion),
            .temporal = giTemporal,
            .block = block,
            .phase = giPhase,
            .prevPhase = prevGiPhase,
            .history = device->bufferAddress(c.buffer(reservoirHistory)),
            .surfaces = device->bufferAddress(c.buffer(ids.diHistoryIn)),
            .reservoirs = device->bufferAddress(c.buffer(ids.giReservoirs)),
            .misses = device->bufferAddress(c.buffer(ids.giMisses)),
            .glassArgs = queue ? device->bufferAddress(c.buffer(ids.giGlassArgs)) : 0,
            .glassQueue = queue ? device->bufferAddress(c.buffer(ids.giGlassQueue)) : 0};
    };
    const auto declareTrace = [&](rg::PassBuilder& pass) {
        readShading(pass);
        readFog(pass);
        pass.read(ids.motion, rg::Access::StorageRead, kCompute);
        pass.read(ids.giHistoryIn, rg::Access::StorageRead, kCompute);
        pass.read(ids.diHistoryIn, rg::Access::StorageRead, kCompute);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        ids.giReservoirs = pass.write(ids.giReservoirs, rg::Access::StorageWrite, kCompute);
        ids.giMisses = pass.write(ids.giMisses, rg::Access::StorageWrite, kCompute);
        // Marks receivers whose ray hit a moving instance (markDynamic).
        ids.signals[4] = pass.write(ids.signals[4], rg::Access::StorageWrite, kCompute);
    };
    {
        auto pass = graph.addPass("gi_trace", rhi::QueueType::Graphics,
                                  [this, params, cellGroups, glass](rg::PassContext& c) {
                                      c.commands().bindPipeline(lighting.giTraceSparse);
                                      c.commands().pushConstants(params(c, ids.giHistoryIn, glass));
                                      c.commands().dispatch(cellGroups[0], cellGroups[1], 1);
                                  });
        declareTrace(pass);
        if (glass) {
            ids.giGlassArgs = pass.write(ids.giGlassArgs, rg::Access::StorageWrite, kCompute);
            ids.giGlassQueue = pass.write(ids.giGlassQueue, rg::Access::StorageWrite, kCompute);
        }
    }
    if (glass) {
        auto pass = graph.addPass("gi_trace_glass", rhi::QueueType::Graphics,
                                  [this, params](rg::PassContext& c) {
                                      c.commands().bindPipeline(lighting.giTraceSparseGlass);
                                      c.commands().pushConstants(params(c, ids.giHistoryIn, true));
                                      c.commands().dispatchIndirect(c.buffer(ids.giGlassArgs), 0);
                                  });
        declareTrace(pass);
        pass.read(ids.giGlassArgs, rg::Access::IndirectRead);
        pass.read(ids.giGlassQueue, rg::Access::StorageRead, kCompute);
    }
    {
        auto pass = graph.addPass(
            "gi_reuse", rhi::QueueType::Graphics, [this, params, cellGroups](rg::PassContext& c) {
                c.commands().bindPipeline(lighting.giReuseSparse);
                c.commands().pushConstants(params(c, ids.giHistoryOut, false));
                c.commands().dispatch(cellGroups[0], cellGroups[1], 1);
            });
        readShading(pass);
        readFog(pass);
        pass.read(ids.giReservoirs, rg::Access::StorageRead, kCompute);
        ids.giHistoryOut = pass.write(ids.giHistoryOut, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass = graph.addPass(
            "gi_upsample", rhi::QueueType::Graphics, [this, params](rg::PassContext& c) {
                c.commands().bindPipeline(lighting.giUpsample);
                c.commands().pushConstants(params(c, ids.giHistoryOut, false));
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readShading(pass);
        readFog(pass);
        pass.read(ids.giHistoryOut, rg::Access::StorageRead, kCompute);
        pass.read(ids.giMisses, rg::Access::StorageRead, kCompute);
        addToSignals(pass);
    }
}

void Renderer::Impl::declareIndirectLighting() {
    const auto import = [&](rhi::BufferHandle buffer, bool written, std::string_view name) {
        return graph.importBuffer(
            buffer,
            rg::ImportDesc{.state = written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    ids.radianceCache = import(radianceCache, cacheWritten, "radiance_cache");
    ids.cacheStaging = import(cacheStaging, cacheWritten, "radiance_cache_staging");
    ids.giHistoryIn =
        import(giHistory[historyParity].buffer, giHistory[historyParity].written, "gi_history_in");
    ids.giHistoryOut = import(giHistory[1 - historyParity].buffer,
                              giHistory[1 - historyParity].written, "gi_history_out");
    ids.giReservoirs = ids.diReservoirs; // Sized for both (declareDirectLighting).
    if (clearCache || !cacheWritten) {
        // A new cache, or a scene, camera or light commit: start from empty slots.
        const bool clearStaging = !cacheWritten;
        auto pass = graph.addPass(
            "cache_clear", rhi::QueueType::Graphics, [this, clearStaging](rg::PassContext& c) {
                c.commands().fillBuffer(c.buffer(ids.radianceCache), 0, kCacheTableBytes, 0);
                if (clearStaging) {
                    c.commands().fillBuffer(c.buffer(ids.cacheStaging), 0, kCacheStagingBytes, 0);
                }
            });
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::TransferDst);
        if (clearStaging) {
            ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::TransferDst);
        }
    }
    importFog();
    {
        // Training segments take their fog in-scattering from the previous frame's volume: this
        // frame's comes after the cache (fog_inject reads it).
        const bool fogHistory = fog.active && fog.historyValid && fog.sourceWritten[fog.parity];
        auto pass = graph.addPass(
            "cache_update", rhi::QueueType::Graphics, [this, fogHistory](rg::PassContext& c) {
                c.commands().bindPipeline(lighting.cacheUpdate);
                c.commands().pushConstants(gpu::CacheUpdateParams{
                    .frame = frameAddress,
                    .gbuffer = gbufferSlots(c),
                    .fogSource = fogHistory ? c.device().sampledIndex(c.texture(ids.fogHistory))
                                            : gpu::kNoFogVolume,
                    .fogSourceDirection =
                        fogHistory ? c.device().sampledIndex(c.texture(ids.fogHistoryDirection))
                                   : gpu::kNoFogVolume,
                    .fogSourceIndirect =
                        fogHistory ? c.device().sampledIndex(c.texture(ids.fogHistoryIndirect))
                                   : gpu::kNoFogVolume,
                    .staging = device->bufferAddress(c.buffer(ids.cacheStaging))});
                // One training path per 8x8 tile (backed by 2-level coarse fallback), 8x8 tiles/wg.
                c.commands().dispatch((frameExtent.width + 63) / 64, (frameExtent.height + 63) / 64,
                                      1);
            });
        readShading(pass);
        if (fogHistory) {
            pass.read(ids.fogHistory, rg::Access::SampledRead, kCompute);
            pass.read(ids.fogHistoryDirection, rg::Access::SampledRead, kCompute);
            pass.read(ids.fogHistoryIndirect, rg::Access::SampledRead, kCompute);
        }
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
    declareFog();
    if (giRate == GiRate::Full) {
        declareGiFull();
    } else {
        declareGiSparse();
    }
    {
        auto pass =
            graph.addPass("spec_trace", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(lighting.specTrace);
                c.commands().pushConstants(gpu::SpecTraceParams{
                    .frame = frameAddress, .gbuffer = gbufferSlots(c), .signals = signalSlots(c)});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readShading(pass);
        readFog(pass);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        addToSignals(pass);
    }
    if (subsurfacePass) {
        // §14: replaces the diffuse signal of subsurface pixels once DI and GI have added theirs.
        auto pass =
            graph.addPass("subsurface", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                c.commands().bindPipeline(pipelines.subsurface);
                c.commands().pushConstants(gpu::SubsurfaceParams{
                    .frame = frameAddress, .gbuffer = gbufferSlots(c), .signals = signalSlots(c)});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readShading(pass);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        addToSignals(pass);
    }
    for (const rg::BufferId b : {ids.radianceCache, ids.cacheStaging, ids.giHistoryIn,
                                 ids.giHistoryOut, ids.diHistoryIn, ids.diHistoryOut}) {
        graph.exportBuffer(b, kComputeRead);
    }
}

} // namespace kagami::renderer
