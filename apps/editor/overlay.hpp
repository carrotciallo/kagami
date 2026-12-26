// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "trial.hpp"

#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/renderer/renderer.hpp>

namespace kagami::editor {
struct Overlay {
    render_2d::FontLibrary fonts;
    render_2d::GlyphAtlas atlas;
    std::unique_ptr<render_2d::QuadBatcher> batch;
    std::optional<Trial> trial;

    explicit Overlay(JobSystem& jobs) : atlas(fonts, jobs) {}
    Result<void> init(const runtime::Registry& scene, rhi::Device& device,
                      std::string_view shaders);
    renderer::OverlayRecorder build(platform::ResizeEvent viewport);
};
} // namespace kagami::editor
