// SPDX-License-Identifier: Apache-2.0
// What a swapchain with generated frames needs from the renderer (docs/rendering.md §7.7): depth
// and motion for the frames in between, and the UI apart from the image.

#include "renderer_impl.hpp"

#include <array>

namespace kagami::renderer {
namespace {

constexpr auto kCompute = rg::ShaderStages::Compute;

[[nodiscard]] std::array<float, 3> axis(const Quat& rotation, const Vec3& direction) {
    const Vec3 rotated = rotate(rotation, direction);
    return {rotated.x, rotated.y, rotated.z};
}

} // namespace

bool Renderer::Impl::generatesFrames(const FrameTarget& target) const {
    return target.swapchain.isValid() && device->swapchainInfo(target.swapchain).frameGeneration;
}

void Renderer::Impl::declareFrameGeneration(const FrameDesc& frame, const FrameTarget& target) {
    if (!generatesFrames(target)) {
        return;
    }
    if (!ids.networkDepth.isValid()) { // The upscaler did not need them.
        declareNetworkInputs({});
    }
    auto pass =
        graph.addPass("generation_inputs", rhi::QueueType::Graphics,
                      [this, &camera = frame.camera, reset = frame.resetHistory,
                       swapchain = target.swapchain](rg::PassContext& c) {
                          c.commands().prepareFrameGeneration(
                              swapchain, {.depth = c.texture(ids.networkDepth),
                                          .motion = c.texture(ids.networkMotion),
                                          .extent = frameExtent,
                                          .jitter = {jitter.x, jitter.y},
                                          .nearPlane = camera.nearPlane,
                                          .verticalFov = equivalentFov(camera),
                                          .position = {static_cast<float>(camera.position.x),
                                                       static_cast<float>(camera.position.y),
                                                       static_cast<float>(camera.position.z)},
                                          .right = axis(camera.rotation, {1, 0, 0}),
                                          .up = axis(camera.rotation, {0, 1, 0}),
                                          .forward = axis(camera.rotation, {0, 0, -1}),
                                          .reset = reset});
                      });
    pass.read(ids.networkDepth, rg::Access::SampledRead, kCompute);
    pass.read(ids.networkMotion, rg::Access::SampledRead, kCompute);
    pass.sideEffect();
}

Result<rg::TextureId> Renderer::Impl::importPresentUi() {
    if (presentUiExtent != outputExtent) {
        device->destroyTexture(presentUi.texture);
        presentUi = {};
        presentUiExtent = {};
        auto texture = device->createTexture(
            {.width = outputExtent.width,
             .height = outputExtent.height,
             .format = rhi::Format::Rgba16Float,
             .usage = rhi::TextureUsage::ColorAttachment | rhi::TextureUsage::Storage,
             .category = rhi::MemoryCategory::TransientTargets,
             .debugName = "present_ui"});
        if (!texture) {
            return std::unexpected(texture.error());
        }
        presentUi.texture = *texture;
        presentUiExtent = outputExtent;
    }
    // Last read by the composition in present(), on the graphics queue as well.
    return graph.importTexture(
        presentUi.texture,
        {.state = presentUi.written
                      ? rg::ResourceState{.access = rg::Access::StorageRead, .stages = kCompute}
                      : rg::ResourceState{},
         .name = "present_ui"});
}

void Renderer::Impl::commitPresentUi(const FrameTarget& target) {
    if (!generatesFrames(target)) {
        return;
    }
    presentUi.written = presentUi.written || ids.ui.isValid();
    device->setPresentOverlay(target.swapchain,
                              {.compose = pipelines.compose,
                               .ui = ids.ui.isValid() ? presentUi.texture : rhi::TextureHandle{},
                               .paperWhiteNits = encode.paperWhiteNits});
}

} // namespace kagami::renderer
