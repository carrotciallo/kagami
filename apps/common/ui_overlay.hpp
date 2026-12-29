// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/jobs.hpp>
#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/render_2d/text.hpp>
#include <kagami/render_2d/ui.hpp>
#include <kagami/renderer/renderer.hpp>

#include <array>
#include <functional>
#include <memory>
#include <span>
#include <string_view>

namespace kagami::app {

/// Draws the UI of a tool over the frame: its fonts, its glyphs and the quads of its last picture.
class UiOverlay {
public:
    /// The device and the jobs outlive it. `shaders` holds the compiled shaders/ modules.
    [[nodiscard]] static Result<std::unique_ptr<UiOverlay>>
    create(JobSystem& jobs, rhi::Device& device, std::string_view shaders, const char* font,
           const char* numberFont);

    [[nodiscard]] const render_2d::FontLibrary& fonts() const { return fonts_; }
    [[nodiscard]] std::span<const render_2d::FontId> chain() const { return chain_; }
    /// For UiTree::numberFont().
    [[nodiscard]] render_2d::FontId numbers() const { return numbers_; }
    /// Takes a new picture of `tree`, which has its layout, over what `below` draws.
    void draw(const render_2d::UiTree& tree,
              const std::function<void(render_2d::QuadBatcher&)>& below = {});
    /// Of the last picture.
    [[nodiscard]] render_2d::QuadBatcher& quads() { return *batch_; }
    /// For the image nodes of the tree.
    [[nodiscard]] render_2d::ImageStore& images() { return batch_->images(); }
    /// Shows the last picture; for the frame that comes next.
    [[nodiscard]] renderer::OverlayRecorder recorder() const;

private:
    explicit UiOverlay(JobSystem& jobs) : atlas_(fonts_, jobs) {}

    render_2d::FontLibrary fonts_;
    std::array<render_2d::FontId, 2> chain_{};
    render_2d::FontId numbers_{};
    render_2d::GlyphAtlas atlas_;
    std::unique_ptr<render_2d::QuadBatcher> batch_;
};

} // namespace kagami::app
