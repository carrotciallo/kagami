// SPDX-License-Identifier: Apache-2.0
#pragma once

// A strip of gray steps, one stop each, that marks the luminance under the pointer (RFC 0006 §6).

#include <kagami/render_2d/ui.hpp>

#include <optional>

namespace kagami::editor {

/// Stops above the middle gray of an exposure; none for black.
[[nodiscard]] std::optional<float> stopsAbove(float nits, float ev100);

class LightMeter {
public:
    /// In `parent`, a row.
    LightMeter(render_2d::UiTree& tree, render_2d::UiNodeId parent);

    /// Without a luminance no step is marked.
    void show(std::optional<float> nits, float ev100);
    void setShown(bool shown);

private:
    render_2d::UiTree* tree_;
    render_2d::UiNodeId strip_;
};

} // namespace kagami::editor
