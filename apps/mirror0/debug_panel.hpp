// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dock.hpp"
#include "frame_statistics.hpp"

#include <kagami/platform/window.hpp>
#include <kagami/render_2d/ui.hpp>
#include <kagami/renderer/renderer.hpp>

#include <span>

namespace kagami::mirror0 {

/// F3 shows or hides a floating panel of frame, pass, memory and residency statistics, which also
/// docks at the sides of the window.
class DebugPanel {
public:
    /// The font library outlives the panel.
    DebugPanel(const render_2d::FontLibrary& fonts, std::span<const render_2d::FontId> chain,
               render_2d::FontId numbers);

    /// True if the viewer must not act on the event.
    bool route(const platform::WindowEventPayload& event);
    /// Shows the numbers of a frame, `seconds` after the last one. False while the panel is hidden;
    /// otherwise it needs a new picture.
    [[nodiscard]] bool update(const renderer::GpuStats& stats, double timestampPeriodNs,
                              platform::ResizeEvent viewport, float seconds);
    [[nodiscard]] render_2d::UiTree& tree() { return tree_; }

private:
    [[nodiscard]] bool visible() const;
    void handleEvents();

    render_2d::UiTree tree_;
    render_2d::UiNodeId root_;
    widgets::Dock dock_;
    app::FrameStatistics statistics_;
};

} // namespace kagami::mirror0
