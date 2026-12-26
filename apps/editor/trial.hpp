// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/ui.hpp>
#include <kagami/runtime/ecs.hpp>

namespace kagami::editor {

/// ED0a previews a paused scene. Selection and exposure belong to the view.
class Trial {
public:
    Trial(const runtime::Registry& scene, const render_2d::FontLibrary& fonts,
          std::span<const render_2d::FontId> chain);
    bool route(const platform::WindowEventPayload& event);
    /// True when the cached draw list needs repainting.
    bool layout(platform::ResizeEvent viewport);
    [[nodiscard]] float exposureOffset() const { return offset_; }
    render_2d::UiTree& tree() { return tree_; }

private:
    void select(runtime::Entity entity);
    void filter(std::string_view query);
    const runtime::Registry& scene_;
    render_2d::UiTree tree_;
    platform::ResizeEvent viewport_{};
    runtime::Entity selected_;
    float offset_ = 0;
    bool menu_ = false;
    bool inspector_ = true;
    bool dirty_ = true;
};

} // namespace kagami::editor
