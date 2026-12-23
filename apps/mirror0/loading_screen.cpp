// SPDX-License-Identifier: Apache-2.0
#include "loading_screen.hpp"

#include <kagami/core/log.hpp>

#include <algorithm>
#include <utility>

namespace kagami::mirror0 {

void LevelLoader::update(runtime::World& world, runtime::AssetLibrary& assets,
                         renderer::Renderer& renderer, double budgetSeconds) {
    if (!request_) {
        request_ = world.takeLevelRequest();
    }
    if (!request_ || world.transactionOpen()) {
        return; // An open transaction could roll the new level back.
    }
    world.setPaused(true);
    const auto loaded = assets.preload(renderer, request_->scene, budgetSeconds);
    if (loaded && !loaded->done()) {
        progress_ = static_cast<float>(loaded->loaded) / static_cast<float>(loaded->total);
        return;
    }
    if (!loaded) {
        logError("level {}: {}", toString(request_->scene), loaded.error().message);
    } else if (auto applied = world.apply(*request_); !applied) {
        logError("level {}: {}", toString(request_->scene), applied.error().message);
    }
    world.setPaused(false);
    request_.reset();
    progress_.reset();
}

Result<std::unique_ptr<LoadingScreen>> LoadingScreen::create(rhi::Device& device,
                                                             std::string_view shaders) {
    auto quads = render_2d::QuadBatcher::create(device, shaders);
    if (!quads) {
        return std::unexpected(quads.error());
    }
    return std::unique_ptr<LoadingScreen>(new LoadingScreen(std::move(*quads)));
}

renderer::OverlayRecorder LoadingScreen::build(float progress, platform::Extent extent) {
    const auto width = static_cast<float>(extent.width);
    const auto height = static_cast<float>(extent.height);
    const float bar = 0.4F * width;
    const float thickness = std::max(2.0F, height / 180.0F);
    const render_2d::UiRect track{(width - bar) / 2.0F, 0.85F * height, bar, thickness};
    quads_->clear();
    quads_->rounded(track, thickness / 2.0F, 0xFFFFFF30U);
    quads_->rounded({track.x, track.y, std::max(thickness, bar * progress), thickness},
                    thickness / 2.0F, 0xFFFFFFE0U);
    return {
        .record =
            [](void* context, rg::RenderGraph& graph, rg::TextureId target, platform::Extent size) {
                return static_cast<render_2d::QuadBatcher*>(context)->record(graph, target, size);
            },
        .context = quads_.get()};
}

} // namespace kagami::mirror0
