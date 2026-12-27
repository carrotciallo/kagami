// SPDX-License-Identifier: Apache-2.0
#include "overlay.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <utility>

namespace kagami::editor {
Result<void> Overlay::init(const runtime::Registry& scene, JobSystem& jobs, rhi::Device& device,
                           std::string_view shaders) {
    auto created = app::UiOverlay::create(jobs, device, shaders, KAGAMI_TOOL_FONT);
    if (!created) {
        return std::unexpected(created.error());
    }
    ui = std::move(*created);
    trial = std::make_unique<Trial>(scene, ui->fonts(), ui->chain(),
                                    platform::userLocale().starts_with("zh") ? Language::Chinese
                                                                             : Language::English);
    // KagamiCheckStrip.cmake looks for this text.
    logInfo("editor: F4 changes between the work view and the full view");
    return {};
}

void Overlay::apply(runtime::World& world, runtime::FrameBuilder& builder) const {
    for (const runtime::Command& command : trial->takeCommands()) {
        if (auto applied = world.apply(command); !applied) {
            logWarn("editor: {}", applied.error().message);
            trial->reload();
            continue;
        }
        builder.keepHistory();
    }
}

renderer::OverlayRecorder Overlay::build(platform::ResizeEvent viewport, float seconds) const {
    // A transition does not jump over a frame that took long.
    constexpr float kLongest = 1.0F / 30.0F;
    if (trial->layout(viewport, std::min(seconds, kLongest))) {
        ui->draw(trial->tree());
    }
    return ui->recorder();
}
} // namespace kagami::editor
