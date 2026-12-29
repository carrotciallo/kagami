// SPDX-License-Identifier: Apache-2.0
// Indirect lighting passes (docs/rendering.md §5): cache_update and cache_resolve train the
// world-space radiance cache, which persists across frames; gi_trace adds one indirect ray per
// pixel or, at a sparse GiRate, per cell with gi_upsample shading every pixel (§5.2.1); spec_trace
// adds glossy and mirror reflections, and subsurface replaces the diffuse light of subsurface
// pixels (§14).

#include "renderer_impl.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

namespace kagami::renderer {

namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
constexpr std::uint64_t kCacheTableBytes =
    (std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheSlot)) +
    (std::uint64_t{gpu::kLightMixCells} * sizeof(std::uint32_t)) +
    (std::uint64_t{gpu::kFogRequests} * sizeof(gpu::FogRequest));
constexpr std::uint64_t kCacheStagingBytes =
    std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheStaging);

// Edge in pixels of the tile that starts one cache training path: denser for the first
// kColdCacheFrames frames of an empty cache, whose cells hold too few samples to hide their noise.
constexpr std::uint32_t kTrainingTile = 8;
constexpr std::uint32_t kColdTrainingTile = 4;
constexpr std::uint32_t kColdCacheFrames = 8;

// While instances move, and for kCacheFadeFrames frames after, a cache cell keeps kCacheFadeKept of
// its samples per frame, so that its light follows theirs.
constexpr float kCacheFadeKept = 0.75F;
// In the frame in which a lamp goes on or off: what a cell holds may be all wrong.
constexpr float kCacheSwitchKept = 0.1F;
constexpr std::uint32_t kCacheFadeFrames = 10;

// The first kWarmGiFrames frames after a denoiser reset trace kWarmGiRays rays per pixel instead of
// one (GiRate::Full): the filter has no history yet to average.
constexpr std::uint32_t kWarmGiRays = 2;
constexpr std::uint32_t kWarmGiFrames = 4;

// gi_trace launches 8x4 threads, over pixels or sparse cells.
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
        graph.addPass("gi_glass_reset", rhi::QueueType::Graphics,
                      [args = ids.giGlassArgs, queue = ids.giGlassQueue](rg::PassContext& c) {
                          c.commands().fillBuffer(c.buffer(args), 0, sizeof(std::uint32_t), 0);
                          c.commands().fillBuffer(c.buffer(args), sizeof(std::uint32_t),
                                                  2 * sizeof(std::uint32_t), 1);
                          c.commands().fillBuffer(c.buffer(queue), 0, sizeof(std::uint32_t), 0);
                      });
    ids.giGlassArgs = pass.write(ids.giGlassArgs, rg::Access::TransferDst);
    ids.giGlassQueue = pass.write(ids.giGlassQueue, rg::Access::TransferDst);
}

// Whether gi_trace trains the cells it finds missing. Not in fog: cache_update's training segments
// carry it (§4.5), gi_trace's continuation does not.
bool Renderer::Impl::giDeposits() const {
    return !fog.active;
}

// With transmissive instances, gi_trace runs the opaque kernel and queues the pixels whose ray
// hits a dielectric; gi_trace_glass follows those through the interfaces (§5.2). The glass
// kernel's registers would otherwise cost every pixel of the frame.
void Renderer::Impl::declareGiRay(std::uint32_t ray, std::uint32_t rays) {
    const auto giGroups = giDispatch(frameExtent.width, frameExtent.height);
    const bool glass = lighting.giTraceGlass.isValid();
    if (glass) {
        declareGlassQueue(std::uint64_t{allocExtent.width} * allocExtent.height);
    }
    // By value: every ray of the frame has its own queue.
    const auto params = [this, glass, ray, rays, args = ids.giGlassArgs,
                         queue = ids.giGlassQueue](rg::PassContext& c) {
        return gpu::GiTraceParams{
            .frame = frameAddress,
            .gbuffer = gbufferSlots(c),
            .signals = signalSlots(c),
            .cacheStaging = giDeposits() ? device->bufferAddress(c.buffer(ids.cacheStaging)) : 0,
            .glassArgs = glass ? device->bufferAddress(c.buffer(args)) : 0,
            .glassQueue = glass ? device->bufferAddress(c.buffer(queue)) : 0,
            .ray = ray,
            .share = 1.0F / static_cast<float>(rays)};
    };
    const auto declareTrace = [&](rg::PassBuilder& pass) {
        readShading(pass);
        readFog(pass);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::StorageWrite, kCompute);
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
                                  [this, params, args = ids.giGlassArgs](rg::PassContext& c) {
                                      c.commands().bindPipeline(lighting.giTraceGlass);
                                      c.commands().pushConstants(params(c));
                                      c.commands().dispatchIndirect(c.buffer(args), 0);
                                  });
        declareTrace(pass);
        pass.read(ids.giGlassArgs, rg::Access::IndirectRead);
        pass.read(ids.giGlassQueue, rg::Access::StorageRead, kCompute);
    }
}

void Renderer::Impl::declareGiFull() {
    const std::uint32_t rays = framesSinceReset < kWarmGiFrames ? kWarmGiRays : 1;
    for (std::uint32_t ray = 0; ray < rays; ++ray) {
        declareGiRay(ray, rays);
    }
}

// §5.2.1: gi_trace runs once per cell at its receiver pixel; gi_upsample shades every pixel from
// the cells around it.
void Renderer::Impl::declareGiSparse() {
    const gpu::UInt2 block{2, giRate == GiRate::Quarter ? 2U : 1U};
    const auto cellsOf = [&](platform::Extent e) {
        return std::array<std::uint32_t, 2>{(e.width + block.x - 1) / block.x,
                                            (e.height + block.y - 1) / block.y};
    };
    const std::array<std::uint32_t, 2> allocCells = cellsOf(allocExtent);
    ids.giSamples = ids.diReservoirs; // Large enough (declareDirectLighting).
    const std::array<std::uint32_t, 2> cells = cellsOf(frameExtent);
    const auto cellGroups = giDispatch(cells[0], cells[1]);
    const bool glass = lighting.giTraceGlass.isValid();
    if (glass) {
        declareGlassQueue(std::uint64_t{allocCells[0]} * allocCells[1]);
    }
    // `trace`: the gi_trace passes, which write the cache staging and, with glass, its queue.
    const auto params = [this, block, glass](rg::PassContext& c, bool trace) {
        const bool queue = trace && glass;
        return gpu::GiSparseParams{
            .frame = frameAddress,
            .gbuffer = gbufferSlots(c),
            .signals = signalSlots(c),
            .block = block,
            .phase = giPhase,
            .samples = device->bufferAddress(c.buffer(ids.giSamples)),
            .cacheStaging =
                trace && giDeposits() ? device->bufferAddress(c.buffer(ids.cacheStaging)) : 0,
            .glassArgs = queue ? device->bufferAddress(c.buffer(ids.giGlassArgs)) : 0,
            .glassQueue = queue ? device->bufferAddress(c.buffer(ids.giGlassQueue)) : 0};
    };
    const auto declareTrace = [&](rg::PassBuilder& pass) {
        readShading(pass);
        readFog(pass);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::StorageWrite, kCompute);
        ids.giSamples = pass.write(ids.giSamples, rg::Access::StorageWrite, kCompute);
        // Marks receivers whose ray hit a moving instance (markSignal).
        ids.signals[4] = pass.write(ids.signals[4], rg::Access::StorageWrite, kCompute);
    };
    {
        auto pass = graph.addPass("gi_trace", rhi::QueueType::Graphics,
                                  [this, params, cellGroups](rg::PassContext& c) {
                                      c.commands().bindPipeline(lighting.giTraceSparse);
                                      c.commands().pushConstants(params(c, true));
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
                                      c.commands().pushConstants(params(c, true));
                                      c.commands().dispatchIndirect(c.buffer(ids.giGlassArgs), 0);
                                  });
        declareTrace(pass);
        pass.read(ids.giGlassArgs, rg::Access::IndirectRead);
        pass.read(ids.giGlassQueue, rg::Access::StorageRead, kCompute);
    }
    {
        auto pass = graph.addPass("gi_upsample", rhi::QueueType::Graphics,
                                  [this, params](rg::PassContext& c) {
                                      c.commands().bindPipeline(lighting.giUpsample);
                                      c.commands().pushConstants(params(c, false));
                                      c.commands().dispatch(groups[0], groups[1], 1);
                                  });
        readShading(pass);
        readFog(pass);
        pass.read(ids.giSamples, rg::Access::StorageRead, kCompute);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        addToSignals(pass);
    }
}

// Empties the staging sums and, with `table`, the radiance cache itself.
void Renderer::Impl::declareCacheClear(bool table) {
    auto pass =
        graph.addPass("cache_clear", rhi::QueueType::Graphics, [this, table](rg::PassContext& c) {
            if (table) {
                c.commands().fillBuffer(c.buffer(ids.radianceCache), 0, kCacheTableBytes, 0);
            }
            c.commands().fillBuffer(c.buffer(ids.cacheStaging), 0, kCacheStagingBytes, 0);
        });
    if (table) {
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::TransferDst);
        coldCacheFrames = kColdCacheFrames;
    }
    ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::TransferDst);
}

float Renderer::Impl::fadeCache(bool cleared) {
    if (cleared) {
        cacheFadeFrames = 0; // Nothing old to fade, whether a light changed or instances move.
        return 1.0F;
    }
    if (dynamicLighting) {
        cacheFadeFrames = kCacheFadeFrames;
    }
    if (cacheFadeFrames == 0) {
        return 1.0F;
    }
    --cacheFadeFrames;
    return emitterTable.powerSwitched ? kCacheSwitchKept : kCacheFadeKept;
}

void Renderer::Impl::declareRadianceCache() {
    const auto import = [&](rhi::BufferHandle buffer, bool written, std::string_view name) {
        return graph.importBuffer(
            buffer,
            rg::ImportDesc{.state = written ? kComputeRead : rg::ResourceState{}, .name = name});
    };
    ids.radianceCache = import(radianceCache, cacheWritten, "radiance_cache");
    ids.cacheStaging = import(cacheStaging, cacheWritten, "radiance_cache_staging");
    // A new cache, or a scene, camera or light commit: start from empty slots.
    const bool clearTable = clearCache || !cacheWritten;
    // Training segments take their fog in-scattering from the previous frame's volume, as
    // fog_inject reads the cache. Without one the fog goes first: its rays follow whole paths where
    // the cache is empty, while cells trained in dark fog would darken the next frames too.
    const bool fogFirst = fog.active && (!fog.historyValid || !fog.sourceWritten[fog.parity]);
    // What the last frame deposited goes with them, or when fog comes up: gi_trace's deposits lack
    // it, and fog_inject adds its own at this frame's exposure.
    const bool clearStaging = clearTable || fogFirst;
    if (clearStaging) {
        declareCacheClear(clearTable);
    }
    // A light that steps in every frame clears the cache every frame: it gets no extra training,
    // which would cost each of its frames.
    const std::uint32_t tile =
        coldCacheFrames == 0 || (clearCache && lightingStepped) ? kTrainingTile : kColdTrainingTile;
    coldCacheFrames -= std::min(coldCacheFrames, 1U);
    const float kept = fadeCache(clearTable);
    // The sums of one frame share one exposure: that of the deposits they start from, or this
    // frame's (writeScene set previousExposure to it).
    const float stagingExposure = clearStaging || cacheStagedExposure == 0.0F
                                      ? autoExposure.previousExposure
                                      : cacheStagedExposure;
    importFog();
    if (fogFirst) {
        declareFog();
    }
    {
        const std::array<rg::TextureId, 3> trainingFog =
            fogFirst ? std::array{ids.fogSource, ids.fogSourceDirection, ids.fogSourceIndirect}
                     : std::array{ids.fogHistory, ids.fogHistoryDirection, ids.fogHistoryIndirect};
        auto pass =
            graph.addPass("cache_update", rhi::QueueType::Graphics,
                          [this, trainingFog, tile, stagingExposure](rg::PassContext& c) {
                              const auto fogSlot = [&](std::size_t i) {
                                  return fog.active
                                             ? c.device().sampledIndex(c.texture(trainingFog.at(i)))
                                             : gpu::kNoFogVolume;
                              };
                              c.commands().bindPipeline(lighting.cacheUpdate);
                              c.commands().pushConstants(gpu::CacheUpdateParams{
                                  .frame = frameAddress,
                                  .gbuffer = gbufferSlots(c),
                                  .fogSource = fogSlot(0),
                                  .fogSourceDirection = fogSlot(1),
                                  .fogSourceIndirect = fogSlot(2),
                                  .tile = tile,
                                  .staging = device->bufferAddress(c.buffer(ids.cacheStaging)),
                                  .stagingExposure = stagingExposure});
                              // One training path per tile, 8x8 tiles per workgroup.
                              const std::uint32_t edge = tile * 8;
                              c.commands().dispatch((frameExtent.width + edge - 1) / edge,
                                                    (frameExtent.height + edge - 1) / edge, 1);
                          });
        readShading(pass);
        if (fog.active) {
            for (const rg::TextureId t : trainingFog) {
                pass.read(t, rg::Access::SampledRead, kCompute);
            }
        }
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::StorageWrite, kCompute);
    }
    {
        auto pass =
            graph.addPass("cache_resolve", rhi::QueueType::Graphics,
                          [this, stagingExposure, kept](rg::PassContext& c) {
                              c.commands().bindPipeline(pipelines.cacheResolve);
                              c.commands().pushConstants(gpu::CacheResolveParams{
                                  .frame = frameAddress,
                                  .staging = device->bufferAddress(c.buffer(ids.cacheStaging)),
                                  .stagingExposure = stagingExposure,
                                  .kept = kept});
                              c.commands().dispatch(gpu::kCacheSlots / 64, 1, 1);
                          });
        pass.read(ids.scene, rg::Access::StorageRead, kCompute);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::StorageWrite, kCompute);
    }
    if (!fogFirst) {
        declareFog();
    }
}

void Renderer::Impl::declareIndirectLighting() {
    declareRadianceCache();
    if (giRate == GiRate::Full) {
        declareGiFull();
    } else {
        declareGiSparse();
    }
    declareShaftMaps();
    {
        const bool shafts = fog.shaftSuns + fog.shaftMirrors > 0;
        const std::uint32_t soft =
            shafts ? device->sampledIndex(fog.soft[1 - fog.parity]) : gpu::kNoFogVolume;
        auto pass = graph.addPass(
            "spec_trace", rhi::QueueType::Graphics, [this, shafts, soft](rg::PassContext& c) {
                c.commands().bindPipeline(lighting.specTrace);
                c.commands().pushConstants(gpu::SpecTraceParams{
                    .frame = frameAddress,
                    .gbuffer = gbufferSlots(c),
                    .signals = signalSlots(c),
                    .imageMotion = storageSlot(c, ids.imageMotion),
                    .fogSourceSoft = soft,
                    .shafts = shafts ? device->bufferAddress(c.buffer(ids.shafts)) : 0});
                c.commands().dispatch(groups[0], groups[1], 1);
            });
        readShading(pass);
        readFog(pass);
        if (shafts) {
            pass.read(ids.fogSourceSoft, rg::Access::SampledRead, kCompute);
            pass.read(ids.shafts, rg::Access::StorageRead, kCompute);
        }
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageWrite, kCompute);
        ids.imageMotion = pass.write(ids.imageMotion, rg::Access::StorageWrite, kCompute);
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
    for (const rg::BufferId b :
         {ids.radianceCache, ids.cacheStaging, ids.diHistoryIn, ids.diHistoryOut}) {
        graph.exportBuffer(b, kComputeRead);
    }
}

} // namespace kagami::renderer
