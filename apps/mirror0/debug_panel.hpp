// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/platform/window.hpp>
#include <kagami/render_2d/debug_overlay.hpp>
#include <kagami/renderer/renderer.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace kagami::mirror0 {

/// F3 shows or hides a window of frame, pass, memory and residency statistics.
class DebugPanel {
public:
    [[nodiscard]] static Result<std::unique_ptr<DebugPanel>> create(rhi::Device& device,
                                                                    std::string_view shaders);

    /// True if the viewer must not act on the event.
    bool handle(const platform::WindowEvent& event);
    /// Builds the frame's window; draw it with the returned recorder.
    [[nodiscard]] renderer::OverlayRecorder build(const renderer::GpuStats& stats,
                                                  double timestampPeriodNs,
                                                  platform::ResizeEvent viewport,
                                                  std::uint64_t nowNs);
    /// When present, pass the state to Window::setTextInput.
    [[nodiscard]] std::optional<platform::TextInputState> takeTextInputState() {
        return overlay_->takeTextInputState();
    }

private:
    explicit DebugPanel(std::unique_ptr<render_2d::DebugOverlay> overlay)
        : overlay_(std::move(overlay)) {}
    void frame(const renderer::GpuStats& stats);
    void passes(const renderer::GpuStats& stats, double timestampPeriodNs);
    void memory(const renderer::GpuStats& stats);

    std::unique_ptr<render_2d::DebugOverlay> overlay_;
    bool visible_ = false;
    std::uint64_t lastNs_ = 0;
    std::array<float, 120> frameMs_{}; ///< Oldest first.
    std::array<char, 32> filter_{};    ///< Shows the passes whose name contains it.
};

} // namespace kagami::mirror0
