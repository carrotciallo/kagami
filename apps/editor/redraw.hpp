// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/renderer/renderer.hpp>

#include <cstdint>
#include <optional>
#include <utility>

namespace kagami::editor {

/// Drawing on demand (RFC 0006 §3.8): what the next frame has to draw, if anything.
class Redraw {
public:
    /// After these frames without a change the histories of the renderer have settled.
    static constexpr std::uint32_t kSettleFrames = 128;

    void sceneChanged() { left_ = kSettleFrames; }
    void overlayChanged() { overlay_ = true; }
    /// Asks for new frames if the scene fills another size than before. True if it does.
    bool resize(platform::Extent extent) {
        const bool changed = std::exchange(extent_, extent) != extent;
        left_ = changed ? kSettleFrames : left_;
        return changed;
    }

    /// `sceneVisible`: false while the scene has no room or cannot be drawn yet.
    [[nodiscard]] std::optional<renderer::SceneMode> next(bool sceneVisible) const {
        if (sceneVisible && left_ > 0) {
            return renderer::SceneMode::RenderAndHold;
        }
        if (!overlay_) {
            return std::nullopt;
        }
        return sceneVisible ? renderer::SceneMode::ShowHeld : renderer::SceneMode::None;
    }
    /// The frame of next() is on its way to the window.
    void drawn(renderer::SceneMode mode) {
        overlay_ = false;
        if (mode == renderer::SceneMode::RenderAndHold) {
            --left_;
        } else if (mode == renderer::SceneMode::None) {
            left_ = kSettleFrames; // It resets the histories.
        }
    }

private:
    platform::Extent extent_;
    std::uint32_t left_ = kSettleFrames;
    bool overlay_ = true;
};

} // namespace kagami::editor
