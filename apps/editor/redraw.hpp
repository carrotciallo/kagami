// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/renderer/renderer.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>

namespace kagami::editor {

/// Drawing on demand (RFC 0006 §3.8): what the next frame has to draw, if anything.
class Redraw {
public:
    /// After these frames without a change the histories of the renderer have settled.
    static constexpr std::uint32_t kSettleFrames = 128;

    /// The reference is the mean of this many frames.
    static constexpr std::uint32_t kReferenceFrames = 512;

    void sceneChanged() {
        left_ = kSettleFrames;
        reference_ = 0;
    }
    /// The same scene has come closer to its full detail.
    void sceneRefined() {
        left_ = converging() ? left_ : kSettleFrames;
        reference_ = converging() ? 0 : reference_;
    }
    /// Whether to make a reference of a scene that stands still.
    void setCompare(bool compare) {
        if (std::exchange(compare_, compare) != compare) {
            reference_ = 0;
            sceneNeeded();
        }
    }
    /// The next frame of the scene belongs to the reference.
    [[nodiscard]] bool converging() const {
        return compare_ && left_ == 0 && reference_ < kReferenceFrames;
    }
    /// The reference is there: from 0 to 1.
    [[nodiscard]] float reference() const {
        return static_cast<float>(reference_) / static_cast<float>(kReferenceFrames);
    }
    void overlayChanged() { overlay_ = true; }
    /// Asks for one new frame of the scene, which has not changed.
    void sceneNeeded() { left_ = std::max(left_, 1U); }
    /// Asks for new frames if the scene fills another size than before. True if it does.
    bool resize(platform::Extent extent) {
        const bool changed = std::exchange(extent_, extent) != extent;
        if (changed) {
            sceneChanged();
        }
        return changed;
    }

    /// `sceneVisible`: false while the scene has no room or cannot be drawn yet.
    [[nodiscard]] std::optional<renderer::SceneMode> next(bool sceneVisible) const {
        if (sceneVisible && (left_ > 0 || converging())) {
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
        if (mode == renderer::SceneMode::None) {
            sceneChanged(); // It resets the histories.
        } else if (mode == renderer::SceneMode::RenderAndHold && converging()) {
            ++reference_;
            left_ = reference_ == kReferenceFrames ? kSettleFrames : 0; // Real time once more.
        } else if (mode == renderer::SceneMode::RenderAndHold) {
            --left_;
            // Another frame in between has ended the mean.
            reference_ = reference_ < kReferenceFrames ? 0 : reference_;
        }
    }

private:
    platform::Extent extent_;
    std::uint32_t left_ = kSettleFrames;
    std::uint32_t reference_ = 0; ///< Frames that the mean has.
    bool compare_ = false;
    bool overlay_ = true;
};

} // namespace kagami::editor
