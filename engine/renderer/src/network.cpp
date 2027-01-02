// SPDX-License-Identifier: Apache-2.0
// The network that denoises and upscales (docs/rendering.md §7.4–§7.5): the passes that prepare
// what it reads and take over what it writes. It keeps its own history.

#include "renderer_impl.hpp"

#include <array>
#include <bit>
#include <cmath>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kSampled{.access = rg::Access::SampledRead, .stages = kCompute};

/// The histories of the previous and of this frame; the caller exports both.
[[nodiscard]] std::array<rg::TextureId, 2>
importHistories(rg::RenderGraph& graph, const std::array<HistoryTexture, 2>& histories,
                std::uint32_t parity, std::string_view name) {
    const auto import = [&](const HistoryTexture& history) {
        return graph.importTexture(
            history.texture,
            {.state = history.written ? kSampled : rg::ResourceState{}, .name = name});
    };
    return {import(histories.at(parity)), import(histories.at(1 - parity))};
}

} // namespace

rg::TextureId Renderer::Impl::declareNetworkInputs(rg::TextureId color) {
    using rg::Access;
    const auto usage = rhi::TextureUsage::Storage | rhi::TextureUsage::Sampled;
    const auto depth = createTarget(rhi::Format::R32Float, usage, "network_depth");
    const auto motion = createTarget(neural() ? rhi::Format::Rgba16Float : rhi::Format::Rg16Float,
                                     usage, "network_motion");
    auto pass = graph.addPass("network_inputs", rhi::QueueType::Graphics,
                              [this, color, depth, motion](rg::PassContext& c) {
                                  c.commands().bindPipeline(pipelines.networkInputs);
                                  c.commands().pushConstants(gpu::NetworkParams{
                                      .frame = frameAddress,
                                      .radiance = storageSlot(c, ids.radiance),
                                      .motion = storageSlot(c, ids.motion),
                                      .position = storageSlot(c, ids.gbuffer[0]),
                                      .color = color.isValid() ? storageSlot(c, color) : 0,
                                      .depth = storageSlot(c, depth),
                                      .networkMotion = storageSlot(c, motion),
                                      .exposure = networkExposure});
                                  c.commands().dispatch(groups[0], groups[1], 1);
                              });
    pass.read(ids.scene, Access::StorageRead, kCompute);
    for (const auto input : {ids.radiance, ids.motion, ids.gbuffer[0]}) {
        pass.read(input, Access::StorageRead, kCompute);
    }
    ids.networkDepth = pass.write(depth, Access::StorageWrite, kCompute);
    ids.networkMotion = pass.write(motion, Access::StorageWrite, kCompute);
    return color.isValid() ? pass.write(color, Access::StorageWrite, kCompute) : color;
}

void Renderer::Impl::declareLightWays(bool valid) {
    using rg::Access;
    const auto [before, now] = importHistories(graph, lightWays, historyParity, "light_ways");
    auto pass = graph.addPass(
        "light_ways", rhi::QueueType::Graphics, [this, before, now, valid](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.lightWay);
            c.commands().pushConstants(
                gpu::LightWayParams{.frame = frameAddress,
                                    .blockLights = device->bufferAddress(c.buffer(ids.blockLights)),
                                    .gbuffer = gbufferSlots(c),
                                    .direct = storageSlot(c, ids.signals.direct),
                                    .motion = storageSlot(c, ids.motion),
                                    .wayIn = c.device().sampledIndex(c.texture(before)),
                                    .wayOut = storageSlot(c, now),
                                    .wayValid = valid ? 1U : 0U});
            const auto side = [](std::uint32_t pixels) {
                return (pixels + (8 * gpu::kLightWayTile) - 1) / (8 * gpu::kLightWayTile);
            };
            c.commands().dispatch(side(frameExtent.width), side(frameExtent.height), 1);
        });
    pass.read(ids.scene, Access::StorageRead, kCompute);
    pass.read(ids.blockLights, Access::StorageRead, kCompute);
    for (const auto input : ids.gbuffer) {
        pass.read(input, Access::StorageRead, kCompute);
    }
    pass.read(ids.visibility, Access::StorageRead, kCompute);
    pass.read(ids.signals.direct, Access::StorageRead, kCompute);
    pass.read(ids.motion, Access::StorageRead, kCompute);
    pass.read(before, Access::SampledRead, kCompute);
    ids.lightWays = pass.write(now, Access::StorageWrite, kCompute);
    graph.exportTexture(before, kSampled);
    graph.exportTexture(ids.lightWays, kSampled);
}

rg::TextureId Renderer::Impl::declareSteadyLight(rg::TextureId result, rg::TextureId color,
                                                 bool valid) {
    using rg::Access;
    const auto [before, now] = importHistories(graph, steadyLight, historyParity, "steady_light");
    auto pass = graph.addPass(
        "network_steady", rhi::QueueType::Graphics,
        [this, result, color, before, now, valid](rg::PassContext& c) {
            const auto& native = ids.native;
            std::uint32_t steadyValid = 0;
            if (valid) {
                steadyValid = movingLightShare <= 0.25F ? 3U : 1U;
                if (movingLightShare <= 0.0F) {
                    steadyValid = 2U;
                }
            }
            c.commands().bindPipeline(pipelines.networkSteady);
            c.commands().pushConstants(gpu::NetworkParams{
                .frame = frameAddress,
                .color = storageSlot(c, color),
                .depth = storageSlot(c, ids.networkDepth),
                .networkMotion = storageSlot(c, ids.networkMotion),
                .result = c.device().sampledIndex(c.texture(result)),
                .upscaled = networkUpscaled ? 1U : 0U,
                .steadyIn = c.device().sampledIndex(c.texture(before)),
                .steadyOut = storageSlot(c, now),
                .steadyValid = steadyValid,
                .shiny = c.device().sampledIndex(c.texture(ids.guides[2])),
                .reactive = storageSlot(c, ids.reactive),
                .distance = nativeSurfaces ? c.device().sampledIndex(c.texture(native.distance))
                                           : gpu::kNoSignal,
                .distanceBefore = nativeSurfaces
                                      ? c.device().sampledIndex(c.texture(native.distanceBefore))
                                      : gpu::kNoSignal,
                .nativeMotion = nativeSurfaces ? storageSlot(c, native.motion) : gpu::kNoSignal});
            c.commands().dispatch((networkExtent.width + 7) / 8, (networkExtent.height + 7) / 8, 1);
        });
    pass.read(ids.scene, Access::StorageRead, kCompute);
    pass.read(ids.networkDepth, Access::StorageRead, kCompute);
    pass.read(ids.networkMotion, Access::StorageRead, kCompute);
    pass.read(color, Access::StorageRead, kCompute);
    pass.read(result, Access::SampledRead, kCompute);
    pass.read(before, Access::SampledRead, kCompute);
    pass.read(ids.guides[2], Access::SampledRead, kCompute);
    pass.read(ids.reactive, Access::StorageRead, kCompute);
    if (nativeSurfaces) {
        pass.read(ids.native.distance, Access::SampledRead, kCompute);
        pass.read(ids.native.distanceBefore, Access::SampledRead, kCompute);
        pass.read(ids.native.motion, Access::StorageRead, kCompute);
    }
    const auto steady = pass.write(now, Access::StorageWrite, kCompute);
    graph.exportTexture(before, kSampled);
    graph.exportTexture(steady, kSampled);
    return steady;
}

rg::TextureId Renderer::Impl::declareNetworkGuides(rg::TextureId color) {
    using rg::Access;
    const auto usage = rhi::TextureUsage::Storage | rhi::TextureUsage::Sampled;
    const auto& r = ids.refraction;
    const std::array surfaces{ids.motion,
                              ids.gbuffer[0],
                              ids.gbuffer[1],
                              ids.gbuffer[5],
                              ids.signals.diffuseAlbedo,
                              ids.signals.specularAlbedo,
                              ids.signals.specular,
                              ids.signals.emission};
    for (rg::TextureId& guide : ids.guides) {
        guide = createTarget(rhi::Format::Rgba16Float, usage, "network_guide");
    }
    ids.tint = createTarget(rhi::Format::Rgba16Float, usage, "network_tint");
    auto pass = graph.addPass("network_guides", rhi::QueueType::Graphics,
                              [this, color](rg::PassContext& c) {
                                  gpu::NetworkGuidesParams params{
                                      .frame = frameAddress,
                                      .visibility = gpu::kNoSignal,
                                      .motion = storageSlot(c, ids.motion),
                                      .position = storageSlot(c, ids.gbuffer[0]),
                                      .normal = storageSlot(c, ids.gbuffer[1]),
                                      .diffuseAlbedo = storageSlot(c, ids.signals.diffuseAlbedo),
                                      .specularAlbedo = storageSlot(c, ids.signals.specularAlbedo),
                                      .emission = storageSlot(c, ids.signals.emission),
                                      .outNormal = storageSlot(c, ids.guides[0]),
                                      .outDiffuseAlbedo = storageSlot(c, ids.guides[1]),
                                      .outSpecularAlbedo = storageSlot(c, ids.guides[2]),
                                      .color = storageSlot(c, color),
                                      .tint = storageSlot(c, ids.tint),
                                      .depth = storageSlot(c, ids.networkDepth),
                                      .networkMotion = storageSlot(c, ids.networkMotion),
                                      .blended = gpu::kNoSignal,
                                      .specular = storageSlot(c, ids.signals.specular),
                                      .image = gpu::kNoSignal,
                                      .exposure = networkExposure,
                                      .way = c.device().sampledIndex(c.texture(ids.lightWays)),
                                      .mirror = storageSlot(c, ids.gbuffer[5]),
                                      .reactive = storageSlot(c, ids.reactive)};
                                  if (ids.blended.isValid()) {
                                      params.blended = storageSlot(c, ids.blended);
                                  }
                                  if (ids.mirrorImage.isValid()) {
                                      params.image = storageSlot(c, ids.mirrorImage);
                                  }
                                  if (refracting) {
                                      const auto& glass = ids.refraction;
                                      params.visibility = storageSlot(c, glass.visibility);
                                      params.guide = storageSlot(c, glass.guide);
                                      params.through = storageSlot(c, glass.through);
                                      params.place = storageSlot(c, glass.place);
                                      params.mirrored = storageSlot(c, glass.mirrored);
                                      params.glassMotion = storageSlot(c, glass.motion);
                                  }
                                  c.commands().bindPipeline(pipelines.networkGuides);
                                  c.commands().pushConstants(params);
                                  c.commands().dispatch(groups[0], groups[1], 1);
                              });
    pass.read(ids.scene, Access::StorageRead, kCompute);
    for (const auto input : surfaces) {
        pass.read(input, Access::StorageRead, kCompute);
    }
    pass.read(ids.lightWays, Access::SampledRead, kCompute);
    if (refracting) {
        for (const auto input : {r.visibility, r.guide, r.through, r.place, r.mirrored, r.motion}) {
            pass.read(input, Access::StorageRead, kCompute);
        }
    }
    if (ids.blended.isValid()) {
        pass.read(ids.blended, Access::StorageRead, kCompute);
    }
    if (ids.mirrorImage.isValid()) {
        pass.read(ids.mirrorImage, Access::StorageRead, kCompute);
    }
    for (rg::TextureId& guide : ids.guides) {
        guide = pass.write(guide, Access::StorageWrite, kCompute);
    }
    ids.tint = pass.write(ids.tint, Access::StorageWrite, kCompute);
    ids.networkDepth = pass.write(ids.networkDepth, Access::StorageWrite, kCompute);
    ids.networkMotion = pass.write(ids.networkMotion, Access::StorageWrite, kCompute);
    ids.reactive = pass.write(ids.reactive, Access::StorageWrite, kCompute);
    return pass.write(color, Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareReconstruction(const CameraDesc& camera, bool valid) {
    using U = rhi::TextureUsage;
    using rg::Access;
    auto color = declareNetworkInputs(
        createTarget(rhi::Format::Rgba16Float, U::Storage | U::Sampled, "network_color"));
    std::array guides{ids.gbuffer[1], ids.signals.diffuseAlbedo, ids.signals.specularAlbedo};
    if (neural()) {
        declareLightWays(valid);
        if (nativeSurfaces) {
            declareNativeSurfaces();
        }
        color = declareNetworkGuides(color);
        guides = ids.guides;
        declareTaau(valid);
    }
    auto result =
        graph.createTexture(rhi::TextureDesc{.width = networkExtent.width,
                                             .height = networkExtent.height,
                                             .format = rhi::Format::Rgba16Float,
                                             .usage = U::Storage | U::Sampled | U::TransferDst,
                                             .category = rhi::MemoryCategory::TransientTargets,
                                             .debugName = "network_result"});
    {
        auto pass = graph.addPass(
            "network", rhi::QueueType::Graphics,
            [this, color, result, valid, guides, &camera](rg::PassContext& c) {
                const rhi::CommandList::Upscale frame{.color = c.texture(color),
                                                      .depth = c.texture(ids.networkDepth),
                                                      .motion = c.texture(ids.networkMotion),
                                                      .reactive = c.texture(ids.reactive),
                                                      .output = c.texture(result),
                                                      .extent = frameExtent,
                                                      .jitter = {jitter.x, jitter.y},
                                                      .exposure = networkExposure,
                                                      .nearPlane = camera.nearPlane,
                                                      .verticalFov = equivalentFov(camera),
                                                      .reset = !valid};
                const float aspect = static_cast<float>(nativeExtent.width) /
                                     static_cast<float>(nativeExtent.height);
                networkUpscaled = c.commands().tryReconstruct(
                    networkOf(upscaler), frame,
                    {.diffuseAlbedo = c.texture(guides[1]),
                     .specularAlbedo = c.texture(guides[2]),
                     .normalRoughness = c.texture(guides[0]),
                     .worldToView =
                         std::bit_cast<std::array<float, 16>>(makeViewMatrix(camera.rotation, {})),
                     .viewToClip =
                         std::bit_cast<std::array<float, 16>>(makeInfiniteReverseZPerspective(
                             camera.verticalFov, aspect, camera.nearPlane))});
            });
        for (const auto input : {color, ids.networkDepth, ids.networkMotion, ids.reactive}) {
            pass.read(input, Access::SampledRead, kCompute);
        }
        for (const auto guide : guides) {
            pass.read(guide, Access::SampledRead, kCompute);
        }
        result = pass.write(result, Access::StorageWrite, kCompute);
    }
    if (neural()) {
        result = declareSteadyLight(result, color, valid && !lampsSwitch);
    }
    if (nativeSurfaces) {
        declareNativeImage(result, color, valid);
        return;
    }
    auto pass = graph.addPass(
        "network_output", rhi::QueueType::Graphics, [this, color, result](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.networkOutput);
            c.commands().pushConstants(gpu::NetworkParams{
                .frame = frameAddress,
                .color = storageSlot(c, color),
                .result =
                    neural() ? c.device().sampledIndex(c.texture(result)) : storageSlot(c, result),
                .output = storageSlot(c, ids.output),
                .upscaled = networkUpscaled ? 1U : 0U,
                .tint = neural() ? storageSlot(c, ids.taauHistoryOut) : gpu::kNoSignal,
                .exposure = networkExposure});
            c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
        });
    pass.read(ids.scene, Access::StorageRead, kCompute);
    pass.read(color, Access::StorageRead, kCompute);
    pass.read(result, neural() ? Access::SampledRead : Access::StorageRead, kCompute);
    if (neural()) {
        pass.read(ids.taauHistoryOut, Access::StorageRead, kCompute);
    }
    ids.output = pass.write(ids.output, Access::StorageWrite, kCompute);
}

} // namespace kagami::renderer
