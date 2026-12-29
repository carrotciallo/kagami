// SPDX-License-Identifier: Apache-2.0
#include "preview.hpp"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <utility>

namespace kagami::editor {
namespace {

constexpr std::uint32_t kFrames = 48; ///< Until the denoiser has settled.
constexpr float kFov = 0.5F;

/// What stands before a gray background, in the light of a studio.
[[nodiscard]] Result<runtime::World> studio(const runtime::Asset& asset, const Guid& material) {
    runtime::Registry scene;
    const runtime::Entity thing = scene.create();
    scene.set(thing, runtime::Transform{});
    scene.set(thing, runtime::Model{.asset = asset.guid});
    if (!material.isNull()) {
        scene.set(thing, runtime::MaterialOverride{.material = material});
    }
    const auto light = [&](float intensity, float yaw, float pitch) {
        const runtime::Entity entity = scene.create();
        scene.set(entity,
                  runtime::Transform{.rotation = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, yaw) *
                                                 quatFromAxisAngle({1.0F, 0.0F, 0.0F}, pitch)});
        scene.set(entity, runtime::Light{.kind = runtime::LightKind::Directional,
                                         .intensity = intensity,
                                         .angularRadius = 0.05F});
    };
    light(3000.0F, 0.9F, -0.8F);
    light(900.0F, -1.2F, -0.3F);
    scene.resource<runtime::Environment>() = {.radiance = {260.0F, 260.0F, 260.0F}};

    const Vec3 center = (asset.boundsMin + asset.boundsMax) * 0.5F;
    const float radius = std::max(length(asset.boundsMax - asset.boundsMin) * 0.5F, 0.001F);
    const Quat view =
        quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.6F) * quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.35F);
    // A ball fills more of the picture than what is in the ball around a box.
    const float distance = radius / std::sin(kFov * 0.5F) * (material.isNull() ? 1.0F : 0.65F);
    const Vec3 eye = center + rotate(view, Vec3{0.0F, 0.0F, distance});
    scene.resource<runtime::Camera>() = {
        .position = {eye.x, eye.y, eye.z}, .rotation = view, .verticalFov = kFov, .ev100 = 9.5F};
    return runtime::World::create(std::move(scene));
}

} // namespace

Result<std::unique_ptr<Previewer>> Previewer::create(rhi::Device& device, std::string_view shaders,
                                                     const std::filesystem::path& cooked) {
    std::unique_ptr<Previewer> out(new Previewer(device));
    auto renderer = renderer::Renderer::create(
        device, {.shaderDirectory = shaders, .fogGrid = renderer::FogGrid::Medium});
    if (!renderer) {
        return std::unexpected(renderer.error());
    }
    out->renderer_ = std::move(*renderer);
    auto builder = runtime::FrameBuilder::create(*out->renderer_);
    if (!builder) {
        return std::unexpected(builder.error());
    }
    out->builder_ = std::make_unique<runtime::FrameBuilder>(std::move(*builder));
    auto assets = runtime::AssetLibrary::open(cooked);
    if (!assets) {
        return std::unexpected(assets.error());
    }
    out->assets_ = std::move(*assets);
    const auto ball = out->assets_.addMesh(*out->renderer_, "preview-ball",
                                           runtime::makeSphere(1.0F, 48, 96), {});
    if (!ball) {
        return std::unexpected(ball.error());
    }
    out->ball_ = *ball;
    return out;
}

Result<void> Previewer::start(const Guid& asset, bool material,
                              const std::optional<runtime::CookedMaterial>& edited) {
    left_ = 0;
    builder_->releaseMaterials(*renderer_);
    assets_.unload(*renderer_, {}); // All but the ball, which is the first one.
    if (auto reloaded = assets_.reload(*renderer_); !reloaded) {
        return std::unexpected(reloaded.error());
    }
    const auto shown = material ? Result<std::uint32_t>(ball_) : assets_.load(*renderer_, asset);
    if (!shown) {
        return std::unexpected(shown.error());
    }
    if (edited) {
        const auto worn =
            assets_.loadMaterial(*renderer_, asset).and_then([&](renderer::MaterialId /*id*/) {
                return assets_.editMaterial(*renderer_, asset, *edited);
            });
        if (!worn) {
            return worn;
        }
    }
    auto world = studio(assets_.at(*shown), material ? asset : Guid{});
    if (!world) {
        return std::unexpected(world.error());
    }
    world_ = std::make_unique<runtime::World>(std::move(*world));
    builder_->invalidateHistory();
    left_ = kFrames;
    return {};
}

Result<std::optional<Previewer::Picture>> Previewer::advance() {
    const auto progress = renderer_->pipelineProgress();
    if (!progress) {
        return std::unexpected(progress.error());
    }
    if (!busy() || !progress->done()) {
        return std::nullopt;
    }
    const auto frame = builder_->build(*world_, assets_, *renderer_);
    if (!frame) {
        return std::unexpected(frame.error());
    }
    if (auto begun = device_->beginFrame(); !begun) {
        return std::unexpected(begun.error());
    }
    const bool last = left_ == 1;
    const auto rendered = renderer_->renderFrame(
        *frame, {.extent = {.width = kPixels, .height = kPixels},
                 .readbacks = last ? renderer::Readback::Display : renderer::Readback::None});
    --left_;
    if (!rendered) {
        left_ = 0;
        return std::unexpected(rendered.error());
    }
    if (!last) {
        return std::nullopt;
    }
    return renderer_->readback().transform(
        [](renderer::FrameReadback read) { return std::optional(std::move(read.display)); });
}

} // namespace kagami::editor
