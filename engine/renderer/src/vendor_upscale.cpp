// SPDX-License-Identifier: Apache-2.0
// Upscalers of GPU vendors (docs/rendering.md §7.5–§7.6): the passes that prepare what they read
// and take over what they write. The upscaler keeps its own history.

#include "renderer_impl.hpp"

#include <array>
#include <bit>
#include <cmath>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;

} // namespace

rg::TextureId Renderer::Impl::declareVendorInputs(rg::TextureId color) {
    using rg::Access;
    const auto usage = rhi::TextureUsage::Storage | rhi::TextureUsage::Sampled;
    const auto depth = createTarget(rhi::Format::R32Float, usage, "vendor_depth");
    const auto motion =
        createTarget(upscaler == Upscaler::Oidn ? rhi::Format::Rgba16Float : rhi::Format::Rg16Float,
                     usage, "vendor_motion");
    auto pass = graph.addPass("vendor_inputs", rhi::QueueType::Graphics,
                              [this, color, depth, motion](rg::PassContext& c) {
                                  c.commands().bindPipeline(pipelines.vendorInputs);
                                  c.commands().pushConstants(gpu::VendorUpscaleParams{
                                      .frame = frameAddress,
                                      .radiance = storageSlot(c, ids.radiance),
                                      .motion = storageSlot(c, ids.motion),
                                      .position = storageSlot(c, ids.gbuffer[0]),
                                      .color = color.isValid() ? storageSlot(c, color) : 0,
                                      .depth = storageSlot(c, depth),
                                      .vendorMotion = storageSlot(c, motion)});
                                  c.commands().dispatch(groups[0], groups[1], 1);
                              });
    pass.read(ids.scene, Access::StorageRead, kCompute);
    for (const auto input : {ids.radiance, ids.motion, ids.gbuffer[0]}) {
        pass.read(input, Access::StorageRead, kCompute);
    }
    ids.vendorDepth = pass.write(depth, Access::StorageWrite, kCompute);
    ids.vendorMotion = pass.write(motion, Access::StorageWrite, kCompute);
    return color.isValid() ? pass.write(color, Access::StorageWrite, kCompute) : color;
}

rg::TextureId Renderer::Impl::declareNetworkGuides(rg::TextureId color) {
    using rg::Access;
    const auto usage = rhi::TextureUsage::Storage | rhi::TextureUsage::Sampled;
    const auto& r = ids.refraction;
    const std::array surfaces{ids.motion, ids.gbuffer[0], ids.gbuffer[1], ids.signals[2],
                              ids.signals[3]};
    for (rg::TextureId& guide : ids.guides) {
        guide = createTarget(rhi::Format::Rgba16Float, usage, "network_guide");
    }
    ids.tint = createTarget(rhi::Format::Rgba16Float, usage, "network_tint");
    auto pass = graph.addPass(
        "network_guides", rhi::QueueType::Graphics, [this, color](rg::PassContext& c) {
            gpu::NetworkGuidesParams params{.frame = frameAddress,
                                            .visibility = gpu::kNoSignal,
                                            .motion = storageSlot(c, ids.motion),
                                            .position = storageSlot(c, ids.gbuffer[0]),
                                            .normal = storageSlot(c, ids.gbuffer[1]),
                                            .diffuseAlbedo = storageSlot(c, ids.signals[2]),
                                            .specularAlbedo = storageSlot(c, ids.signals[3]),
                                            .outNormal = storageSlot(c, ids.guides[0]),
                                            .outDiffuseAlbedo = storageSlot(c, ids.guides[1]),
                                            .outSpecularAlbedo = storageSlot(c, ids.guides[2]),
                                            .color = storageSlot(c, color),
                                            .tint = storageSlot(c, ids.tint),
                                            .depth = storageSlot(c, ids.vendorDepth),
                                            .vendorMotion = storageSlot(c, ids.vendorMotion),
                                            .padding = 0};
            if (refracting) {
                const auto& glass = ids.refraction;
                params.visibility = storageSlot(c, glass.visibility);
                params.guide = storageSlot(c, glass.guide);
                params.through = storageSlot(c, glass.through);
                params.place = storageSlot(c, glass.place);
                params.glassMotion = storageSlot(c, glass.frameMotion);
            }
            c.commands().bindPipeline(pipelines.networkGuides);
            c.commands().pushConstants(params);
            c.commands().dispatch(groups[0], groups[1], 1);
        });
    pass.read(ids.scene, Access::StorageRead, kCompute);
    for (const auto input : surfaces) {
        pass.read(input, Access::StorageRead, kCompute);
    }
    if (refracting) {
        for (const auto input : {r.visibility, r.guide, r.through, r.place, r.frameMotion}) {
            pass.read(input, Access::StorageRead, kCompute);
        }
    }
    for (rg::TextureId& guide : ids.guides) {
        guide = pass.write(guide, Access::StorageWrite, kCompute);
    }
    ids.tint = pass.write(ids.tint, Access::StorageWrite, kCompute);
    ids.vendorDepth = pass.write(ids.vendorDepth, Access::StorageWrite, kCompute);
    ids.vendorMotion = pass.write(ids.vendorMotion, Access::StorageWrite, kCompute);
    return pass.write(color, Access::StorageWrite, kCompute);
}

void Renderer::Impl::declareVendorUpscale(const CameraDesc& camera, bool valid) {
    using U = rhi::TextureUsage;
    using rg::Access;
    auto color = declareVendorInputs(
        createTarget(rhi::Format::Rgba16Float, U::Storage | U::Sampled, "vendor_color"));
    std::array guides{ids.gbuffer[1], ids.signals[2], ids.signals[3]};
    if (neural()) {
        color = declareNetworkGuides(color);
        guides = ids.guides;
        declareTaau(valid, TaauInput::Tint);
    }
    auto result =
        graph.createTexture(rhi::TextureDesc{.width = vendorExtent.width,
                                             .height = vendorExtent.height,
                                             .format = rhi::Format::Rgba16Float,
                                             .usage = U::Storage | U::Sampled | U::TransferDst,
                                             .category = rhi::MemoryCategory::TransientTargets,
                                             .debugName = "vendor_result"});
    {
        auto pass = graph.addPass(
            "vendor_upscale", rhi::QueueType::Graphics,
            [this, color, result, valid, guides, &camera](rg::PassContext& c) {
                const rhi::CommandList::Upscale frame{
                    .color = c.texture(color),
                    .depth = c.texture(ids.vendorDepth),
                    .motion = c.texture(ids.vendorMotion),
                    .reactive = c.texture(ids.reactive),
                    .output = c.texture(result),
                    .extent = frameExtent,
                    .jitter = {jitter.x, jitter.y},
                    .exposure = 1.0F / (1.2F * std::exp2(autoExposure.frameEv100)),
                    .nearPlane = camera.nearPlane,
                    .verticalFov = equivalentFov(camera),
                    .reset = !valid};
                if (!reconstructs) {
                    vendorUpscaled = c.commands().tryUpscale(*vendorOf(upscaler), frame);
                    return;
                }
                const float aspect = static_cast<float>(nativeExtent.width) /
                                     static_cast<float>(nativeExtent.height);
                vendorUpscaled = c.commands().tryRayReconstruction(
                    *vendorOf(upscaler), frame,
                    {.diffuseAlbedo = c.texture(guides[1]),
                     .specularAlbedo = c.texture(guides[2]),
                     .normalRoughness = c.texture(guides[0]),
                     .worldToView =
                         std::bit_cast<std::array<float, 16>>(makeViewMatrix(camera.rotation, {})),
                     .viewToClip =
                         std::bit_cast<std::array<float, 16>>(makeInfiniteReverseZPerspective(
                             camera.verticalFov, aspect, camera.nearPlane))});
            });
        for (const auto input : {color, ids.vendorDepth, ids.vendorMotion, ids.reactive}) {
            pass.read(input, Access::SampledRead, kCompute);
        }
        if (reconstructs) {
            for (const auto guide : guides) {
                pass.read(guide, Access::SampledRead, kCompute);
            }
        }
        result = pass.write(result, Access::StorageWrite, kCompute);
    }
    auto pass = graph.addPass(
        "vendor_output", rhi::QueueType::Graphics, [this, color, result](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.vendorOutput);
            c.commands().pushConstants(gpu::VendorUpscaleParams{
                .frame = frameAddress,
                .color = storageSlot(c, color),
                .result =
                    neural() ? c.device().sampledIndex(c.texture(result)) : storageSlot(c, result),
                .output = storageSlot(c, ids.output),
                .upscaled = vendorUpscaled ? 1U : 0U,
                .tint = neural() ? storageSlot(c, ids.taauHistoryOut) : gpu::kNoSignal});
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
