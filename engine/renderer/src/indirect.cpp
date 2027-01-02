// SPDX-License-Identifier: Apache-2.0
// Indirect lighting passes (docs/rendering.md §5): cache_update and cache_resolve train the
// world-space radiance cache, which persists across frames; gi_trace sends one indirect ray per
// block of pixels; spec_trace adds glossy and mirror reflections, and subsurface the diffuse light
// of subsurface pixels (§14). light_compose joins them all into the scene radiance (§6.1).

#include "renderer_impl.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>
#include <utility>

namespace kagami::renderer {

namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kComputeRead{.access = rg::Access::StorageRead, .stages = kCompute};
constexpr std::uint64_t kCacheTableBytes =
    (std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheSlot)) +
    (std::uint64_t{gpu::kLightMixCells} * sizeof(std::uint32_t)) +
    (std::uint64_t{gpu::kFogRequests} * sizeof(gpu::FogRequest)) +
    (std::uint64_t{gpu::kRayLightWords} * sizeof(std::uint32_t));
constexpr std::uint64_t kCacheStagingBytes =
    std::uint64_t{gpu::kCacheSlots} * sizeof(gpu::CacheStaging);

// Edge in pixels of the tile that starts one cache training path: denser for the first
// kColdCacheFrames frames of an empty cache, whose cells hold too few samples to hide their noise.
constexpr std::uint32_t kTrainingTile = 8;
constexpr std::uint32_t kLargeTrainingTile = 12; // Of images beyond kLargeImage pixels.
constexpr std::uint32_t kLargeImage = 1280 * 720;
constexpr std::uint32_t kColdTrainingTile = 4;
constexpr std::uint32_t kColdCacheFrames = 8;

// While the emitters move that all the light comes from, a cache cell keeps this share of its
// samples per frame, so that its light follows theirs. Of those that bring a part of the light it
// loses that part as many: a scooter on the street left the cells of every room with few samples,
// whose light then boiled, and whose rays had to be lit anew.
constexpr float kCacheFadeKept = 0.75F;
constexpr float kCacheFadeDecay = 0.9F; // Per frame, once they rest.

constexpr std::uint32_t blocksOf(std::uint32_t pixels, std::uint32_t side) {
    return (pixels + side - 1) / side;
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

// Room for the pixels that a quick kernel leaves to the others (shaders/common/ray_queue.slang).
RayQueue Renderer::Impl::createRayQueue(std::uint64_t rays, std::string_view name) {
    return {.buffer = graph.createBuffer(
                rhi::BufferDesc{.size = (gpu::kRayQueueHeader + rays) * sizeof(std::uint32_t),
                                .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::Indirect |
                                         rhi::BufferUsage::TransferDst,
                                .category = rhi::MemoryCategory::TransientTargets,
                                .debugName = name}),
            .rays = static_cast<std::uint32_t>(rays)};
}

void Renderer::Impl::useQueue(rg::PassBuilder& pass, RayQueue& queue, Rays rays) {
    if (rays == Rays::Quick) {
        queue.buffer = pass.write(queue.buffer, rg::Access::StorageWrite, kCompute);
        return;
    }
    pass.read(queue.buffer, rg::Access::IndirectRead, kCompute);
}

void Renderer::Impl::dispatchQueue(rg::PassContext& c, const RayQueue& queue, Rays rays) {
    c.commands().dispatchIndirect(c.buffer(queue.buffer),
                                  (rays == Rays::Shade ? 0 : 4) * sizeof(std::uint32_t));
}

void Renderer::Impl::declareGiTrace(Rays rays) {
    constexpr std::array<std::string_view, 3> kNames{"gi_quick", "gi_shade", "gi_trace"};
    const rhi::PipelineHandle pipeline = std::array{pipelines.giQuick, pipelines.giShade,
                                                    lighting.giTrace}[std::to_underlying(rays)];
    auto pass =
        graph.addPass(kNames[std::to_underlying(rays)], rhi::QueueType::Graphics,
                      [this, rays, pipeline](rg::PassContext& c) {
                          c.commands().bindPipeline(pipeline);
                          c.commands().pushConstants(gpu::GiTraceParams{
                              .frame = frameAddress,
                              .gbuffer = gbufferSlots(c),
                              .signals = signalSlots(c),
                              .cacheStaging = device->bufferAddress(c.buffer(ids.cacheStaging)),
                              .blockLights = device->bufferAddress(c.buffer(ids.blockLights)),
                              .queue = device->bufferAddress(c.buffer(ids.rayQueues.gi.buffer))});
                          if (rays != Rays::Quick) {
                              dispatchQueue(c, ids.rayQueues.gi, rays);
                              return;
                          }
                          // 8x8 threads, one per block.
                          c.commands().dispatch((blocksOf(frameExtent.width, giBlock) + 7) / 8,
                                                (blocksOf(frameExtent.height, giBlock) + 7) / 8, 1);
                      });
    useQueue(pass, ids.rayQueues.gi, rays);
    readShading(pass);
    readFog(pass);
    readAlbedos(pass);
    ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageShared, kCompute);
    ids.cacheStaging = pass.write(ids.cacheStaging, rg::Access::StorageShared, kCompute);
    ids.blockLights = pass.write(ids.blockLights, rg::Access::StorageWrite, kCompute);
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

// The share of its samples that a cell keeps in this frame.
float Renderer::Impl::cacheKept(bool cleared) {
    if (cleared) {
        cacheFadeShare = 0.0F; // Nothing old to fade.
        return 1.0F;
    }
    constexpr float kLeastShare = 1e-3F;
    cacheFadeShare = std::max(cacheFadeShare * kCacheFadeDecay, movingLightShare);
    cacheFadeShare = cacheFadeShare < kLeastShare ? 0.0F : cacheFadeShare;
    return lampsSwitch ? 0.0F : std::lerp(1.0F, kCacheFadeKept, cacheFadeShare);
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
    // In the frame in which a lamp goes on or off, what the cache and the deposits hold may be all
    // wrong: drop the deposits and the old weights, and resolve before the rays read it. The slots
    // and the training rate stay.
    const bool clearStaging = clearTable || fogFirst || lampsSwitch;
    if (clearStaging) {
        declareCacheClear(clearTable);
    }
    // A light that steps in every frame clears the cache every frame: it gets no extra training,
    // which would cost each of its frames.
    const bool warm = coldCacheFrames == 0;
    const std::uint32_t usualTile =
        frameExtent.width * frameExtent.height > kLargeImage ? kLargeTrainingTile : kTrainingTile;
    const std::uint32_t tile =
        warm || (clearCache && lightingStepped) ? usualTile : kColdTrainingTile;
    coldCacheFrames -= std::min(coldCacheFrames, 1U);
    const float kept = cacheKept(clearTable);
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
            .settled = warm && !clearStaging,
            .tile = tile,
            .kept = kept,
            .stagingExposure = stagingExposure};
}

void Renderer::Impl::declareCacheUpdate(const CacheFrame& cache) {
    const std::array<rg::TextureId, 3> trainingFog =
        cache.fogFirst
            ? std::array{ids.fogSource, ids.fogSourceDirection, ids.fogSourceIndirect}
            : std::array{ids.fogHistory, ids.fogHistoryDirection, ids.fogHistoryIndirect};
    auto pass = graph.addPass(
        "cache_update", rhi::QueueType::Graphics,
        [this, trainingFog, tile = cache.tile,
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
    // Not for its own sake: direct_light would wait for them behind this pass, and for its longest
    // path, too.
    pass.read(ids.diTiles, rg::Access::StorageRead, kCompute);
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

void Renderer::Impl::declareSpecTrace(Rays rays) {
    constexpr std::array<std::string_view, 3> kNames{"spec_quick", "spec_shade", "spec_trace"};
    const rhi::PipelineHandle pipeline = std::array{pipelines.specQuick, pipelines.specShade,
                                                    lighting.specTrace}[std::to_underlying(rays)];
    const bool shafts = fog.shaftSuns + fog.shaftMirrors > 0;
    const std::uint32_t soft =
        shafts ? device->sampledIndex(fog.soft[1 - fog.parity]) : gpu::kNoFogVolume;
    auto pass =
        graph.addPass(kNames[std::to_underlying(rays)], rhi::QueueType::Graphics,
                      [this, rays, pipeline, shafts, soft](rg::PassContext& c) {
                          c.commands().bindPipeline(pipeline);
                          c.commands().pushConstants(gpu::SpecTraceParams{
                              .frame = frameAddress,
                              .gbuffer = gbufferSlots(c),
                              .signals = signalSlots(c),
                              .fogSourceSoft = soft,
                              .image = ids.mirrorImage.isValid() ? storageSlot(c, ids.mirrorImage)
                                                                 : gpu::kNoSignal,
                              .shafts = shafts ? device->bufferAddress(c.buffer(ids.shafts)) : 0,
                              .queue = device->bufferAddress(c.buffer(ids.rayQueues.spec.buffer))});
                          if (rays == Rays::Quick) {
                              c.commands().dispatch(groups[0], groups[1], 1);
                          } else {
                              dispatchQueue(c, ids.rayQueues.spec, rays);
                          }
                      });
    useQueue(pass, ids.rayQueues.spec, rays);
    if (ids.mirrorImage.isValid()) {
        ids.mirrorImage = pass.write(ids.mirrorImage, rg::Access::StorageWrite, kCompute);
    }
    readShading(pass);
    readFog(pass);
    if (shafts) {
        pass.read(ids.fogSourceSoft, rg::Access::SampledRead, kCompute);
        pass.read(ids.shafts, rg::Access::StorageRead, kCompute);
    }
    ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageShared, kCompute);
    readAlbedos(pass);
    ids.signals.specular = pass.write(ids.signals.specular, rg::Access::StorageWrite, kCompute);
    ids.signals.emission = pass.write(ids.signals.emission, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareSubsurface() {
    if (!subsurfacePass) {
        return;
    }
    // §14: what direct_light and gi_trace leave out of subsurface pixels, over the former's signal.
    auto pass = graph.addPass("subsurface", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
        c.commands().bindPipeline(pipelines.subsurface);
        c.commands().pushConstants(gpu::SubsurfaceParams{
            .frame = frameAddress, .gbuffer = gbufferSlots(c), .signals = signalSlots(c)});
        c.commands().dispatch(groups[0], groups[1], 1);
    });
    readShading(pass);
    readAlbedos(pass);
    ids.radianceCache = pass.write(ids.radianceCache, rg::Access::StorageShared, kCompute);
    ids.signals.direct = pass.write(ids.signals.direct, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareLightCompose() {
    const bool shafts = fog.shaftSuns + fog.shaftMirrors > 0;
    auto pass = graph.addPass(
        "light_compose", rhi::QueueType::Graphics, [this, shafts](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.lightCompose);
            c.commands().pushConstants(gpu::LightComposeParams{
                .frame = frameAddress,
                .gbuffer = gbufferSlots(c),
                .signals = signalSlots(c),
                .shafts = shafts ? device->bufferAddress(c.buffer(ids.shafts)) : 0,
                .radiance = storageSlot(c, ids.radiance),
                .blockLights = device->bufferAddress(c.buffer(ids.blockLights))});
            c.commands().dispatch(groups[0], groups[1], 1);
        });
    pass.read(ids.scene, rg::Access::StorageRead, kCompute);
    for (const rg::TextureId t : ids.gbuffer) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    readAlbedos(pass);
    for (const rg::TextureId t : {ids.signals.specular, ids.signals.emission, ids.signals.direct}) {
        pass.read(t, rg::Access::StorageRead, kCompute);
    }
    pass.read(ids.blockLights, rg::Access::StorageRead, kCompute);
    if (shafts) {
        pass.read(ids.shafts, rg::Access::StorageRead, kCompute);
    }
    readSky(pass);
    readFog(pass);
    ids.radiance = pass.write(ids.radiance, rg::Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareDirectAndIndirect() {
    lateCache.reset(); // Of a frame that was given up.
    ids.blockLights = graph.createBuffer(rhi::BufferDesc{
        .size = std::uint64_t{blocksOf(allocExtent.width, finestGiBlock)} *
                blocksOf(allocExtent.height, finestGiBlock) * sizeof(gpu::BlockLight),
        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferDst,
        .category = rhi::MemoryCategory::TransientTargets,
        .debugName = "block_lights"});
    {
        // The first use of a transient is ordered after all earlier work: here, so that gi_trace
        // and spec_trace are free to overlap their neighbours.
        auto& q = ids.rayQueues;
        const std::uint64_t pixels = std::uint64_t{allocExtent.width} * allocExtent.height;
        q.gi = createRayQueue(std::uint64_t{blocksOf(allocExtent.width, finestGiBlock)} *
                                  blocksOf(allocExtent.height, finestGiBlock),
                              "gi_rays");
        q.spec = createRayQueue(pixels, "spec_rays");
        if (refracting) {
            q.glass = createRayQueue(pixels, "glass_rays");
        }
        auto pass =
            graph.addPass("lighting_begin", rhi::QueueType::Graphics, [this](rg::PassContext& c) {
                constexpr std::uint64_t kWord = sizeof(std::uint32_t);
                for (const RayQueue& list :
                     {ids.rayQueues.gi, ids.rayQueues.spec, ids.rayQueues.glass}) {
                    if (!list.buffer.isValid()) {
                        continue;
                    }
                    const rhi::BufferHandle queue = c.buffer(list.buffer);
                    for (const std::uint64_t head : {0U, 4U}) { // No group of 1 x 1, no ray.
                        c.commands().fillBuffer(queue, head * kWord, kWord, 0);
                        c.commands().fillBuffer(queue, (head + 1) * kWord, 2 * kWord, 1);
                        c.commands().fillBuffer(queue, (head + 3) * kWord, kWord, 0);
                    }
                    c.commands().fillBuffer(queue, 8 * kWord, kWord, list.rays);
                }
            });
        for (RayQueue* queue : {&q.gi, &q.spec, &q.glass}) {
            if (queue->buffer.isValid()) {
                queue->buffer = pass.write(queue->buffer, rg::Access::TransferDst);
            }
        }
        ids.blockLights = pass.write(ids.blockLights, rg::Access::TransferDst);
        if (neural()) {
            ids.mirrorImage =
                pass.write(createTarget(rhi::Format::Rgba16Float,
                                        rhi::TextureUsage::Storage | rhi::TextureUsage::TransferDst,
                                        "mirror_image"),
                           rg::Access::TransferDst);
        }
    }
    if (refracting) {
        declareRefractionPrepass();
    }
    declareLightTiles();
    const CacheFrame cache = beginRadianceCache();
    if (cache.settled) {
        // Each writes a signal of its own and needs nothing of the others, so that they run at
        // once: few of the rays go on for long, and a pass on its own would wait for the last of
        // them. The rays find the cache as the frame before left it.
        declareFog();
        declareShaftMaps();
        declareRefractionTrace(Rays::Quick);
        declareCacheUpdate(cache);
        declareSpecTrace(Rays::Quick);
        declareDirectLight();
        declareGiTrace(Rays::Quick);
        for (const Rays rays : {Rays::Shade, Rays::Full}) {
            declareRefractionTrace(rays);
            declareSpecTrace(rays);
            declareGiTrace(rays);
        }
        lateCache = cache;
    } else {
        declareDirectLight();
        declareCacheUpdate(cache);
        declareCacheResolve(cache);
        if (!cache.fogFirst) {
            declareFog();
        }
        declareShaftMaps();
        for (const Rays rays : {Rays::Quick, Rays::Shade, Rays::Full}) {
            declareGiTrace(rays);
            declareSpecTrace(rays);
            declareRefractionTrace(rays);
        }
    }
    declareSubsurface();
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
