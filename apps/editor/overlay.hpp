// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "trial.hpp"
#include "ui_overlay.hpp"

#include <kagami/runtime/frame_builder.hpp>

#include <memory>

namespace kagami::editor {
struct Overlay {
    std::unique_ptr<app::UiOverlay> ui;
    std::unique_ptr<Trial> trial;

    Result<void> init(const runtime::Registry& scene, JobSystem& jobs, rhi::Device& device,
                      std::string_view shaders);
    /// Applies the edits of the user to `world`, before `builder` builds the next frame from it.
    void apply(runtime::World& world, runtime::FrameBuilder& builder) const;
    /// `seconds` after the last call.
    [[nodiscard]] renderer::OverlayRecorder build(platform::ResizeEvent viewport,
                                                  float seconds) const;
};
} // namespace kagami::editor
