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
    const auto motion = createTarget(rhi::Format::Rg16Float, usage, "vendor_motion");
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

void Renderer::Impl::declareVendorUpscale(const CameraDesc& camera, bool valid) {
    using U = rhi::TextureUsage;
    using rg::Access;
    const auto color = declareVendorInputs(
        createTarget(rhi::Format::Rgba16Float, U::Storage | U::Sampled, "vendor_color"));
    auto result =
        createNativeTarget(rhi::Format::Rgba16Float, U::Storage | U::TransferDst, "vendor_result");
    {
        auto pass = graph.addPass(
            "vendor_upscale", rhi::QueueType::Graphics,
            [this, color, result, valid, &camera](rg::PassContext& c) {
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
                    frame, {.diffuseAlbedo = c.texture(ids.signals[2]),
                            .specularAlbedo = c.texture(ids.signals[3]),
                            .normalRoughness = c.texture(ids.gbuffer[1]),
                            .worldToView = std::bit_cast<std::array<float, 16>>(
                                makeViewMatrix(camera.rotation, {})),
                            .viewToClip = std::bit_cast<std::array<float, 16>>(
                                makeInfiniteReverseZPerspective(camera.verticalFov, aspect,
                                                                camera.nearPlane))});
            });
        for (const auto input : {color, ids.vendorDepth, ids.vendorMotion, ids.reactive}) {
            pass.read(input, Access::SampledRead, kCompute);
        }
        if (reconstructs) {
            for (const auto guide : {ids.signals[2], ids.signals[3], ids.gbuffer[1]}) {
                pass.read(guide, Access::SampledRead, kCompute);
            }
        }
        result = pass.write(result, Access::StorageWrite, kCompute);
    }
    auto pass = graph.addPass(
        "vendor_output", rhi::QueueType::Graphics, [this, color, result](rg::PassContext& c) {
            c.commands().bindPipeline(pipelines.vendorOutput);
            c.commands().pushConstants(
                gpu::VendorUpscaleParams{.frame = frameAddress,
                                         .color = storageSlot(c, color),
                                         .result = storageSlot(c, result),
                                         .output = storageSlot(c, ids.output),
                                         .upscaled = vendorUpscaled ? 1U : 0U});
            c.commands().dispatch(nativeGroups[0], nativeGroups[1], 1);
        });
    pass.read(ids.scene, Access::StorageRead, kCompute);
    pass.read(color, Access::StorageRead, kCompute);
    pass.read(result, Access::StorageRead, kCompute);
    ids.output = pass.write(ids.output, Access::StorageWrite, kCompute);
}

} // namespace kagami::renderer
