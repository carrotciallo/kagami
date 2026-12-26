// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "trial.hpp"

#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/frame_builder.hpp>

namespace kagami::editor {
struct Overlay {
    render_2d::FontLibrary fonts;
    render_2d::GlyphAtlas atlas;
    std::unique_ptr<render_2d::QuadBatcher> batch;
    std::unique_ptr<Trial> trial;
    std::uint64_t shownAt = 0; ///< Nanoseconds.

    explicit Overlay(JobSystem& jobs) : atlas(fonts, jobs) {}
    Result<void> init(const runtime::Registry& scene, rhi::Device& device,
                      std::string_view shaders);
    /// Applies the edits of the user to `world`, before `builder` builds the next frame from it.
    void apply(runtime::World& world, runtime::FrameBuilder& builder) const;
    renderer::OverlayRecorder build(platform::ResizeEvent viewport);
};
} // namespace kagami::editor
