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
constexpr std::uint32_t kNetworkTrainingTile =
    12; // A network's light is as good with half the paths.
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
constexpr std::uint32_t blocksOf(std::uint32_t pixels) {
    return (pixels + gpu::kLightBlock - 1) / gpu::kLightBlock;
}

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
                            .debugName = name,
                            .concurrent = true});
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
    auto pass = addLightingPass(
        "gi_glass_reset", [args = ids.giGlassArgs, queue = ids.giGlassQueue](rg::PassContext& c) {
            c.commands().fillBuffer(c.buffer(args), 0, sizeof(std::uint32_t), 0);
            c.commands().fillBuffer(c.buffer(args), sizeof(std::uint32_t),
                                    2 * sizeof(std::uint32_t), 1);
            c.commands().fillBuffer(c.buffer(queue), 0, sizeof(std::uint32_t), 0);
        });
    ids.giGlassArgs = pass.write(ids.giGlassArgs, rg::Access::TransferDst);
    ids.giGlassQueue = pass.write(ids.giGlassQueue, rg::Access::TransferDst);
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
        return gpu::GiTraceParams{.frame = frameAddress,
                                  .gbuffer = gbufferSlots(c),
                                  .signals = signalSlots(c),
                                  .cacheStaging = device->bufferAddress(c.buffer(ids.cacheStaging)),
                                  .glassArgs = glass ? device->bufferAddress(c.buffer(args)) : 0,
                                  .glassQueue = glass ? device->bufferAddress(c.buffer(queue)) : 0,
                                  .ray = ray,
                                  .share = 1.0F / static_cast<float>(rays),
                                  .seen = seenLight(c)};
    };
    const auto declareTrace = [&](rg::PassBuilder& pass) {
        readShading(pass);
        readFog(pass);
        readSeenLight(pass);
        ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageShared, kCompute);
        ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::StorageShared, kCompute);
        addToSignals(pass);
    };
    {
        auto pass = addLightingPass("gi_trace", [this, giGroups, params](rg::PassContext& c) {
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
        auto pass = addLightingPass("gi_trace_glass",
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

void Renderer::Impl::declareNetworkGi() {
    auto pass = addLightingPass("gi_trace", [this](rg::PassContext& c) {
        c.commands().bindPipeline(pipelines.networkGi);
        c.commands().pushConstants(
            gpu::GiTraceParams{.frame = frameAddress,
                               .gbuffer = gbufferSlots(c),
                               .signals = signalSlots(c),
                               .cacheStaging = device->bufferAddress(c.buffer(ids.cacheStaging)),
                               .blockLights = device->bufferAddress(c.buffer(ids.blockLights)),
                               .seen = seenLight(c)});
        const auto giGroups = giDispatch(blocksOf(frameExtent.width), blocksOf(frameExtent.height));
        c.commands().dispatch(giGroups[0], giGroups[1], 1);
    });
    readShading(pass);
    readFog(pass);
    readSeenLight(pass);
    pass.read(ids.signals[2], rg::Access::StorageRead, kCompute);
    pass.read(ids.signals[3], rg::Access::StorageRead, kCompute);
    ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageShared, kCompute);
    ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::StorageShared, kCompute);
    ids.blockLights = pass.write(ids.blockLights, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareGiFull() {
    const std::uint32_t rays = framesSinceReset < kWarmGiFrames ? kWarmGiRays : 1;
    for (std::uint32_t ray = 0; ray < rays; ++ray) {
        declareGiRay(ray, rays);
    }
}

gpu::UInt2 Renderer::Impl::giBlock() const {
    return {2, giRate == GiRate::Quarter ? 2U : 1U};
}

std::array<std::uint32_t, 2> Renderer::Impl::giCells(platform::Extent e) const {
    const gpu::UInt2 block = giBlock();
    return {(e.width + block.x - 1) / block.x, (e.height + block.y - 1) / block.y};
}

// `trace`: for the gi_trace passes, which write the cache staging and, with glass, its queue.
gpu::GiSparseParams Renderer::Impl::giSparseParams(const rg::PassContext& c, bool trace) const {
    const bool queue = trace && lighting.giTraceGlass.isValid();
    return {.frame = frameAddress,
            .gbuffer = gbufferSlots(c),
            .signals = signalSlots(c),
            .block = giBlock(),
            .phase = giPhase,
            .samples = device->bufferAddress(c.buffer(ids.giSamples)),
            .cacheStaging = trace ? device->bufferAddress(c.buffer(ids.cacheStaging)) : 0,
            .glassArgs = queue ? device->bufferAddress(c.buffer(ids.giGlassArgs)) : 0,
            .glassQueue = queue ? device->bufferAddress(c.buffer(ids.giGlassQueue)) : 0,
            .seen = seenLight(c)};
}

void Renderer::Impl::useSparseTrace(rg::PassBuilder& pass) {
    readShading(pass);
    readFog(pass);
    readSeenLight(pass);
    ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageShared, kCompute);
    ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::StorageShared, kCompute);
    ids.giSamples = pass.write(ids.giSamples, rg::Access::StorageWrite, kCompute);
    // Marks receivers whose ray hit a moving instance (markSignal).
    ids.marks = pass.write(ids.marks, rg::Access::StorageShared, kCompute);
}

void Renderer::Impl::declareSparseTrace() {
    const auto cells = giCells(frameExtent);
    const auto cellGroups = giDispatch(cells[0], cells[1]);
    auto pass = addLightingPass("gi_trace", [this, cellGroups](rg::PassContext& c) {
        c.commands().bindPipeline(lighting.giTraceSparse);
        c.commands().pushConstants(giSparseParams(c, true));
        c.commands().dispatch(cellGroups[0], cellGroups[1], 1);
    });
    useSparseTrace(pass);
    if (lighting.giTraceGlass.isValid()) {
        ids.giGlassArgs = pass.write(ids.giGlassArgs, rg::Access::StorageWrite, kCompute);
        ids.giGlassQueue = pass.write(ids.giGlassQueue, rg::Access::StorageWrite, kCompute);
    }
}

void Renderer::Impl::declareSparseGlass() {
    if (!lighting.giTraceGlass.isValid()) {
        return;
    }
    auto pass = addLightingPass("gi_trace_glass", [this](rg::PassContext& c) {
        c.commands().bindPipeline(lighting.giTraceSparseGlass);
        c.commands().pushConstants(giSparseParams(c, true));
        c.commands().dispatchIndirect(c.buffer(ids.giGlassArgs), 0);
    });
    useSparseTrace(pass);
    pass.read(ids.giGlassArgs, rg::Access::IndirectRead);
    pass.read(ids.giGlassQueue, rg::Access::StorageRead, kCompute);
}

void Renderer::Impl::declareGiUpsample() {
    auto pass = addLightingPass("gi_upsample", [this](rg::PassContext& c) {
        c.commands().bindPipeline(lighting.giUpsample);
        c.commands().pushConstants(giSparseParams(c, false));
        c.commands().dispatch(groups[0], groups[1], 1);
    });
    readShading(pass);
    readFog(pass);
    pass.read(ids.giSamples, rg::Access::StorageRead, kCompute);
    ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageShared, kCompute);
    addToSignals(pass);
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
    return lampsSwitch ? kCacheSwitchKept : kCacheFadeKept;
}

// Imports the cache and clears it where it starts over; and the fog, which goes first then.
Renderer::Impl::CacheFrame Renderer::Impl::beginRadianceCache() {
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
    const bool warm = coldCacheFrames == 0;
    const std::uint32_t warmTile = neural() ? kNetworkTrainingTile : kTrainingTile;
    const std::uint32_t tile =
        warm || (clearCache && lightingStepped) ? warmTile : kColdTrainingTile;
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
    return {.fogFirst = fogFirst,
            .settled = warm && !clearTable && !fogFirst,
            .tile = tile,
            .kept = kept,
            .stagingExposure = stagingExposure};
}

void Renderer::Impl::declareCacheUpdate(const CacheFrame& cache) {
    const std::array<rg::TextureId, 3> trainingFog =
        cache.fogFirst
            ? std::array{ids.fogSource, ids.fogSourceDirection, ids.fogSourceIndirect}
            : std::array{ids.fogHistory, ids.fogHistoryDirection, ids.fogHistoryIndirect};
    auto pass = addLightingPass(
        "cache_update", [this, trainingFog, tile = cache.tile,
                         stagingExposure = cache.stagingExposure](rg::PassContext& c) {
            const auto fogSlot = [&](std::size_t i) {
                return fog.active ? c.device().sampledIndex(c.texture(trainingFog.at(i)))
                                  : gpu::kNoFogVolume;
            };
            c.commands().bindPipeline(lighting.cacheUpdate);
            c.commands().pushConstants(
                gpu::CacheUpdateParams{.frame = frameAddress,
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
    if (neural()) {
        // Not for its own sake: network_direct would wait for them behind this pass, and for its
        // longest path, too.
        pass.read(ids.diTiles, rg::Access::StorageRead, kCompute);
    }
    ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageShared, kCompute);
    ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::StorageShared, kCompute);
}

void Renderer::Impl::declareCacheResolve(const CacheFrame& cache) {
    auto pass = graph.addPass(
        "cache_resolve", rhi::QueueType::Graphics,
        [this, stagingExposure = cache.stagingExposure, kept = cache.kept](rg::PassContext& c) {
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

// Rays that end on what the camera saw take its light from there (shaders/common/seen_light.slang).
bool Renderer::Impl::seesLight() const {
    return lightingDivisor > 1 && framesSinceReset > 0 && diHistoryValid && !reconstructs;
}

gpu::SeenLight Renderer::Impl::seenLight(const rg::PassContext& c) const {
    if (!seesLight()) {
        return {};
    }
    return {.surfaces = device->bufferAddress(c.buffer(ids.diHistoryIn)),
            .diffuse = storageSlot(c, ids.denoiserIn[kDnSlow]),
            .specular = storageSlot(c, ids.denoiserIn[kDnSlow + 1]),
            .direct = storageSlot(c, ids.denoiserIn[kDnSlow + 2])};
}

void Renderer::Impl::readSeenLight(rg::PassBuilder& pass) const {
    if (seesLight()) {
        pass.read(ids.diHistoryIn, rg::Access::StorageRead, kCompute);
        for (std::size_t i = 0; i < 3; ++i) {
            pass.read(ids.denoiserIn.at(kDnSlow + i), rg::Access::StorageRead, kCompute);
        }
    }
}

void Renderer::Impl::declareSpecTrace() {
    const bool shafts = fog.shaftSuns + fog.shaftMirrors > 0;
    const std::uint32_t soft =
        shafts ? device->sampledIndex(fog.soft[1 - fog.parity]) : gpu::kNoFogVolume;
    auto pass = addLightingPass("spec_trace", [this, shafts, soft](rg::PassContext& c) {
        c.commands().bindPipeline(lighting.specTrace);
        c.commands().pushConstants(
            gpu::SpecTraceParams{.frame = frameAddress,
                                 .gbuffer = gbufferSlots(c),
                                 .signals = signalSlots(c),
                                 .imageMotion = storageSlot(c, ids.imageMotion),
                                 .fogSourceSoft = soft,
                                 .shafts = shafts ? device->bufferAddress(c.buffer(ids.shafts)) : 0,
                                 .seen = seenLight(c)});
        c.commands().dispatch(groups[0], groups[1], 1);
    });
    readShading(pass);
    readFog(pass);
    readSeenLight(pass);
    if (shafts) {
        pass.read(ids.fogSourceSoft, rg::Access::SampledRead, kCompute);
        pass.read(ids.shafts, rg::Access::StorageRead, kCompute);
    }
    ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageShared, kCompute);
    ids.imageMotion = pass.write(ids.imageMotion, rg::Access::StorageWrite, kCompute);
    addToSignals(pass);
}

void Renderer::Impl::declareSubsurface() {
    if (!subsurfacePass) {
        return;
    }
    // §14: replaces the diffuse signal of subsurface pixels once DI and GI have added theirs.
    auto pass = addLightingPass("subsurface", [this](rg::PassContext& c) {
        c.commands().bindPipeline(pipelines.subsurface);
        c.commands().pushConstants(gpu::SubsurfaceParams{
            .frame = frameAddress, .gbuffer = gbufferSlots(c), .signals = signalSlots(c)});
        c.commands().dispatch(groups[0], groups[1], 1);
    });
    readShading(pass);
    ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageShared, kCompute);
    addToSignals(pass);
}

// Clears the marks and creates what the overlapping passes write first: their own first use of a
// transient would order them after all earlier work.
void Renderer::Impl::beginLighting() {
    const std::uint64_t pixels = std::uint64_t{allocExtent.width} * allocExtent.height;
    const auto create = [this](std::uint64_t bytes, std::string_view name) {
        return graph.createBuffer(
            rhi::BufferDesc{.size = bytes,
                            .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst,
                            .category = rhi::MemoryCategory::TransientTargets,
                            .debugName = name});
    };
    const std::uint64_t markBytes = pixels * sizeof(std::uint32_t);
    ids.marks = create(markBytes, "marks");
    const bool sparse = giRate != GiRate::Full;
    if (sparse) {
        const auto cells = giCells(allocExtent);
        const std::uint64_t count = std::uint64_t{cells[0]} * cells[1];
        ids.giSamples = create(count * sizeof(gpu::GiSample), "gi_samples");
        if (lighting.giTraceGlass.isValid()) {
            declareGlassQueue(count);
        }
    }
    if (neural()) {
        ids.blockLights = create(std::uint64_t{blocksOf(allocExtent.width)} *
                                     blocksOf(allocExtent.height) * sizeof(gpu::BlockLight),
                                 "block_lights");
    }
    auto pass = addLightingPass("marks_clear", [this, markBytes](rg::PassContext& c) {
        c.commands().fillBuffer(c.buffer(ids.marks), 0, markBytes, 0);
    });
    ids.marks = pass.write(ids.marks, rg::Access::TransferDst);
    if (sparse) {
        ids.giSamples = pass.write(ids.giSamples, rg::Access::TransferDst);
    }
    if (neural()) {
        ids.blockLights = pass.write(ids.blockLights, rg::Access::TransferDst);
    }
    ids.imageMotion = pass.write(ids.imageMotion, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareDirectAndIndirect() {
    lateCache.reset(); // Of a frame that was given up.
    importDirectHistory();
    beginLighting();
    // Beside a lighting grid the glass joins the lighting passes, and only the image needs the
    // surfaces of the whole frame.
    const bool gridGlass = lightingDivisor > 1 && refracting;
    const bool networkGlass = neural() && refracting;
    if (gridGlass) {
        // Ahead of the passes that wait for the TLAS, and of compute, which the hardware does not
        // overlap with it.
        swapGrids();
        declareRefractionPrepass();
        swapGrids();
    } else if (networkGlass) {
        declareRefractionPrepass();
    }
    declareLightTiles();
    const CacheFrame cache = beginRadianceCache();
    const auto traceGlass = [this, gridGlass, networkGlass] {
        if (networkGlass) {
            declareRefractionTrace({});
        }
        if (gridGlass) {
            swapGrids();
            declareRefractionTrace({});
            swapGrids();
        }
    };
    const auto resolveFrame = [this] {
        if (lightingDivisor > 1) {
            swapGrids();
            declareResolve();
            swapGrids();
        }
    };
    if (neural() && cache.settled) {
        // Each writes a signal of its own, so that they run at once, as below.
        declareFog();
        declareShaftMaps();
        traceGlass();
        declareCacheUpdate(cache);
        declareSpecTrace();
        declareNetworkDirect();
        declareNetworkGi();
        lateCache = cache;
    } else if (giRate != GiRate::Full && cache.settled) {
        // Few of the rays go on for long, and each pass waits for the last of them. So the passes
        // that need nothing of each other run at once, GI rays with the cache as the frame before
        // left it.
        declareFog();
        declareShaftMaps();
        traceGlass();
        declareCacheUpdate(cache);
        declareSparseTrace();
        declareSpecTrace();
        declareDirectCandidates();
        // Alone: at the same time as di_reuse the two take 0.6 ms longer (4K, RX 7900 XT).
        declareSparseGlass();
        declareDirectReuse();
        resolveFrame();
        declareGiUpsample();
        lateCache = cache;
    } else {
        if (neural()) {
            declareNetworkDirect();
        } else {
            declareDirectCandidates();
            declareDirectReuse();
        }
        declareCacheUpdate(cache);
        declareCacheResolve(cache);
        if (!cache.fogFirst) {
            declareFog();
        }
        if (neural()) {
            declareNetworkGi();
        } else if (giRate == GiRate::Full) {
            declareGiFull();
        } else {
            declareSparseTrace();
            declareSparseGlass();
            declareGiUpsample();
        }
        declareShaftMaps();
        declareSpecTrace();
        traceGlass();
        resolveFrame();
    }
    declareSubsurface();
    for (const rg::BufferId b : {ids.diHistoryIn, ids.diHistoryOut}) {
        graph.exportBuffer(b, kComputeRead);
    }
}

// Behind the last pass that traces: training that is still under way when the lighting is done
// then holds nothing back.
void Renderer::Impl::finishRadianceCache() {
    if (const auto cache = std::exchange(lateCache, std::nullopt)) {
        declareCacheResolve(*cache);
    }
    graph.exportBuffer(ids.radianceCache, kComputeRead);
    graph.exportBuffer(ids.cacheStaging, kComputeRead);
}

} // namespace kagami::renderer
