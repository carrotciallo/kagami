// SPDX-License-Identifier: Apache-2.0
#include "loading_screen.hpp"

#include <kagami/core/log.hpp>

#include <algorithm>
#include <set>
#include <utility>

namespace kagami::app {

Result<void> LevelLoader::release(const Holders& holders, const runtime::LoadLevel& level) {
    return holders.assets.reach(level.scene, holders.world.registry(), level.keep)
        .transform([&holders](const std::set<Guid>& needed) {
            holders.builder.releaseMaterials(holders.renderer);
            holders.assets.unload(holders.renderer, needed);
            if (holders.player != nullptr) {
                holders.player->unload(needed);
            }
        });
}

Result<runtime::LoadProgress>
LevelLoader::load(const Holders& holders, const runtime::LoadLevel& level, double budgetSeconds) {
    return holders.assets.preload(holders.renderer, level.scene, budgetSeconds)
        .and_then([&](const runtime::LoadProgress& progress) -> Result<runtime::LoadProgress> {
            if (!progress.done()) {
                return progress;
            }
            return holders.world.apply(level).transform(
                [&progress](const runtime::CommandResult&) { return progress; });
        });
}

bool LevelLoader::update(const Holders& holders, double budgetSeconds) {
    const bool started = request_ && progress_;
    if (!request_) {
        request_ = holders.world.takeLevelRequest();
    }
    if (!request_ || holders.world.transactionOpen()) {
        return false; // An open transaction could roll the new level back.
    }
    if (!started) {
        wasPaused_ = !holders.world.ticking();
    }
    holders.world.setPaused(true);
    bool released = started;
    const auto loaded = (started ? Result<void>{} : release(holders, *request_)).and_then([&] {
        released = true;
        return load(holders, *request_, budgetSeconds);
    });
    if (loaded && !loaded->done()) {
        progress_ = static_cast<float>(loaded->loaded) / static_cast<float>(loaded->total);
        return false;
    }
    if (!loaded) {
        logError("level {}: {}", toString(request_->scene), loaded.error().message);
    }
    if (loaded || !released) {
        holders.world.setPaused(wasPaused_);
    }
    request_.reset();
    progress_.reset();
    return loaded.has_value();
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
    quads_->rounded({0.0F, 0.0F, width, height}, 0.0F, 0x000000FFU); // A level warms up behind it.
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

} // namespace kagami::app
