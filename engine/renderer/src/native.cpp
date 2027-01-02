// SPDX-License-Identifier: Apache-2.0
// Surfaces of the native extent under light of fewer pixels (docs/rendering.md §7.8): their
// material, the light of the network on them, and temporal anti-aliasing of the image.

#include "history_textures.hpp"

#include <array>
#include <cstddef>
#include <string_view>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;
constexpr rg::ResourceState kSampled{.access = rg::Access::SampledRead, .stages = kCompute};
/// Of frames, which have samples at eight places of a pixel.
constexpr float kMostHistory = 16.0F;
/// In the frame in which a lamp goes on or off: enough to hide the jagged edges of a single frame.
constexpr float kSwitchedHistory = 1.0F;

} // namespace

Result<void> Renderer::Impl::ensureNativeHistory() {
    if (!nativeSurfaces) {
        retireHistoryTextures(*device, colorHistory);
        retireHistoryTextures(*device, nativeDepths);
        return {};
    }
    if (colorHistory[0].texture.isValid()) {
        return {};
    }
    taauValid = false;
    const auto allocate = [this](rhi::Format format, std::string_view name) {
        return allocateHistoryTextures<2>(*device, [&, this](std::size_t) {
            return rhi::TextureDesc{.width = nativeExtent.width,
                                    .height = nativeExtent.height,
                                    .format = format,
                                    .usage =
                                        rhi::TextureUsage::Storage | rhi::TextureUsage::Sampled,
                                    .category = rhi::MemoryCategory::TransientTargets,
                                    .debugName = name};
        });
    };
    auto distances = allocate(rhi::Format::R32Float, "native_distance");
    if (!distances) {
        return std::unexpected(distances.error());
    }
    auto colors = allocate(rhi::Format::Rgba16Float, "taa_history");
    if (!colors) {
        retireHistoryTextures(*device, *distances);
        return std::unexpected(colors.error());
    }
    nativeDepths = *distances;
    colorHistory = *colors;
    return {};
}

void Renderer::Impl::declareNativeSurfaces() {
    using U = rhi::TextureUsage;
    using rg::Access;
    auto& n = ids.native;
    if (refracting) {
        n.glass = createNativeTarget(rhi::Format::Rg32Uint, U::ColorAttachment | U::Storage,
                                     "native_glass");
        auto motion = createNativeTarget(rhi::Format::Rg32Float, U::ColorAttachment | U::Storage,
                                         "native_glass_motion");
        declareGlassDraws({.visibility = &n.glass,
                           .depth = &n.depth,
                           .frame = nativeAddress,
                           .extent = nativeExtent},
                          motion);
    }
    const auto import = [&](const HistoryTexture& from) {
        return graph.importTexture(
            from.texture,
            {.state = from.written ? kSampled : rg::ResourceState{}, .name = "native_distance"});
    };
    n.distanceBefore = import(nativeDepths.at(historyParity));
    n.distance = import(nativeDepths.at(1 - historyParity));
    const auto target = [this](std::string_view name) {
        return createNativeTarget(rhi::Format::Rgba16Float, U::Storage, name);
    };
    n.normal = target("native_normal");
    n.tint = target("native_tint");
    n.motion = target("native_motion");
    // What flat mirrors show then takes their place, and each pixel is compared with those around
    // it.
    const auto add = [this](std::string_view name, rhi::PipelineHandle pipeline, bool rays) {
        auto& to = ids.native;
        auto pass =
            graph.addPass(name, rhi::QueueType::Graphics, [this, pipeline](rg::PassContext& c) {
                const auto& t = ids.native;
                c.commands().bindPipeline(pipeline);
                c.commands().pushConstants(gpu::NativeParams{
                    .frame = nativeAddress,
                    .lightExtent = {frameExtent.width, frameExtent.height},
                    .lightJitter = jitter,
                    .visibility = storageSlot(c, t.visibility),
                    .glass = refracting ? storageSlot(c, t.glass) : gpu::kNoSignal,
                    .raster = c.device().sampledIndex(c.texture(t.depth)),
                    .way = c.device().sampledIndex(c.texture(ids.lightWays)),
                    .texel = static_cast<float>(nativeExtent.width) /
                             static_cast<float>(networkExtent.width),
                    .normal = storageSlot(c, t.normal),
                    .tint = storageSlot(c, t.tint),
                    .motion = storageSlot(c, t.motion),
                    .depth = storageSlot(c, t.distance),
                    .exposure = networkExposure});
                c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
            });
        pass.read(ids.scene, Access::StorageRead, kCompute);
        pass.read(ids.bsdfLuts, Access::StorageRead, kCompute);
        pass.read(to.visibility, Access::StorageRead, kCompute);
        if (refracting) {
            pass.read(to.glass, Access::StorageRead, kCompute);
        }
        pass.read(to.depth, Access::SampledRead, kCompute);
        pass.read(ids.lightWays, Access::SampledRead, kCompute);
        readSky(pass);
        readFog(pass);
        if (rays) {
            pass.read(ids.tlas, Access::AccelerationStructureRead, kCompute);
        }
        for (rg::TextureId* written : {&to.normal, &to.tint, &to.motion, &to.distance}) {
            *written = pass.write(*written, Access::StorageWrite, kCompute);
        }
    };
    add("native_surface", pipelines.nativeSurface, false);
    add("native_mirrors", pipelines.nativeMirrors, true);
    add("native_edges", pipelines.nativeEdges, false);
}

void Renderer::Impl::declareNativeImage(rg::TextureId light, rg::TextureId color, bool valid) {
    using rg::Access;
    auto& n = ids.native;
    n.color =
        createNativeTarget(rhi::Format::Rgba16Float, rhi::TextureUsage::Storage, "native_color");
    {
        auto pass = graph.addPass(
            "native_compose", rhi::QueueType::Graphics, [this, light, color](rg::PassContext& c) {
                const auto& from = ids.native;
                c.commands().bindPipeline(pipelines.nativeCompose);
                c.commands().pushConstants(gpu::NativeParams{
                    .frame = nativeAddress,
                    .lightExtent = {frameExtent.width, frameExtent.height},
                    .lightJitter = jitter,
                    .visibility = storageSlot(c, from.visibility),
                    .normal = storageSlot(c, from.normal),
                    .tint = storageSlot(c, from.tint),
                    .motion = storageSlot(c, from.motion),
                    .depth = storageSlot(c, from.distance),
                    .exposure = networkExposure,
                    .upscaled = networkUpscaled ? 1U : 0U,
                    .light = c.device().sampledIndex(c.texture(light)),
                    .color = storageSlot(c, color),
                    .networkMotion = storageSlot(c, ids.networkMotion),
                    .reactive = storageSlot(c, ids.reactive),
                    .blended = ids.blended.isValid() ? storageSlot(c, ids.blended) : gpu::kNoSignal,
                    .tintHistory = storageSlot(c, ids.taauHistoryOut),
                    .output = storageSlot(c, from.color)});
                c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
            });
        pass.read(ids.scene, Access::StorageRead, kCompute);
        for (const auto input : {n.visibility, n.normal, n.tint, n.distance, color,
                                 ids.networkMotion, ids.reactive, ids.taauHistoryOut}) {
            pass.read(input, Access::StorageRead, kCompute);
        }
        if (ids.blended.isValid()) {
            pass.read(ids.blended, Access::StorageRead, kCompute);
        }
        pass.read(light, Access::SampledRead, kCompute);
        n.motion = pass.write(n.motion, Access::StorageWrite, kCompute);
        n.color = pass.write(n.color, Access::StorageWrite, kCompute);
    }
    const auto import = [&](const HistoryTexture& from) {
        return graph.importTexture(
            from.texture,
            {.state = from.written ? kSampled : rg::ResourceState{}, .name = "taa_history"});
    };
    const auto before = import(colorHistory.at(historyParity));
    auto now = import(colorHistory.at(1 - historyParity));
    auto pass = graph.addPass(
        "taa", rhi::QueueType::Graphics, [this, before, now, valid](rg::PassContext& c) {
            const auto sampled = [&c](rg::TextureId id) {
                return c.device().sampledIndex(c.texture(id));
            };
            const auto& from = ids.native;
            c.commands().bindPipeline(pipelines.taau);
            c.commands().pushConstants(
                gpu::TaauParams{.frame = nativeAddress,
                                .radiance = storageSlot(c, from.color),
                                .motion = storageSlot(c, from.motion),
                                .reactive = gpu::kNoSignal,
                                .depth = sampled(from.depth),
                                .historyIn = sampled(before),
                                .historyOut = storageSlot(c, now),
                                .output = storageSlot(c, ids.output),
                                .historyValid = valid ? 1U : 0U,
                                .maxHistory = lampsSwitch ? kSwitchedHistory : kMostHistory,
                                .distance = sampled(from.distance),
                                .distanceBefore = sampled(from.distanceBefore),
                                .exposure = networkExposure});
            c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
        });
    pass.read(ids.scene, Access::StorageRead, kCompute);
    pass.read(n.color, Access::StorageRead, kCompute);
    pass.read(n.motion, Access::StorageRead, kCompute);
    for (const auto input : {n.depth, n.distance, n.distanceBefore, before}) {
        pass.read(input, Access::SampledRead, kCompute);
    }
    now = pass.write(now, Access::StorageWrite, kCompute);
    ids.output = pass.write(ids.output, Access::StorageWrite, kCompute);
    for (const auto kept : {before, now, n.distance, n.distanceBefore}) {
        graph.exportTexture(kept, kSampled);
    }
}

} // namespace kagami::renderer
