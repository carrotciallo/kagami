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

void Renderer::Impl::declareVendorUpscale(const CameraDesc& camera, bool valid) {
    using U = rhi::TextureUsage;
    using rg::Access;
    const auto usage = U::Storage | U::Sampled;
    auto color = createTarget(rhi::Format::Rgba16Float, usage, "vendor_color");
    auto depth = createTarget(rhi::Format::R32Float, usage, "vendor_depth");
    auto motion = createTarget(rhi::Format::Rg16Float, usage, "vendor_motion");
    auto result =
        createNativeTarget(rhi::Format::Rgba16Float, U::Storage | U::TransferDst, "vendor_result");
    {
        auto pass = graph.addPass("vendor_inputs", rhi::QueueType::Graphics,
                                  [this, color, depth, motion](rg::PassContext& c) {
                                      c.commands().bindPipeline(pipelines.vendorInputs);
                                      c.commands().pushConstants(gpu::VendorUpscaleParams{
                                          .frame = frameAddress,
                                          .radiance = storageSlot(c, ids.radiance),
                                          .motion = storageSlot(c, ids.motion),
                                          .position = storageSlot(c, ids.gbuffer[0]),
                                          .color = storageSlot(c, color),
                                          .depth = storageSlot(c, depth),
                                          .vendorMotion = storageSlot(c, motion)});
                                      c.commands().dispatch(groups[0], groups[1], 1);
                                  });
        pass.read(ids.scene, Access::StorageRead, kCompute);
        for (const auto input : {ids.radiance, ids.motion, ids.gbuffer[0]}) {
            pass.read(input, Access::StorageRead, kCompute);
        }
        for (auto* target : {&color, &depth, &motion}) {
            *target = pass.write(*target, Access::StorageWrite, kCompute);
        }
    }
    {
        auto pass =
            graph.addPass("vendor_upscale", rhi::QueueType::Graphics,
                          [this, color, depth, motion, result, valid, &camera](rg::PassContext& c) {
                              const rhi::CommandList::Upscale frame{
                                  .color = c.texture(color),
                                  .depth = c.texture(depth),
                                  .motion = c.texture(motion),
                                  .reactive = c.texture(ids.reactive),
                                  .output = c.texture(result),
                                  .extent = frameExtent,
                                  .jitter = {jitter.x, jitter.y},
                                  .exposure = 1.0F / (1.2F * std::exp2(autoExposure.frameEv100)),
                                  .reset = !valid};
                              if (!reconstructs) {
                                  vendorUpscaled = c.commands().tryDlss(frame);
                                  return;
                              }
                              const float aspect = static_cast<float>(frameExtent.width) /
                                                   static_cast<float>(frameExtent.height);
                              vendorUpscaled = c.commands().tryRayReconstruction(
                                  frame, {.diffuseAlbedo = c.texture(ids.signals[2]),
                                          .specularAlbedo = c.texture(ids.signals[3]),
                                          .normalRoughness = c.texture(ids.gbuffer[1]),
                                          .worldToView = std::bit_cast<std::array<float, 16>>(
                                              makeViewMatrix(camera.rotation, {})),
                                          .viewToClip = std::bit_cast<std::array<float, 16>>(
                                              makeInfiniteReverseZPerspective(
                                                  camera.verticalFov, aspect, camera.nearPlane))});
                          });
        for (const auto input : {color, depth, motion, ids.reactive}) {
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
