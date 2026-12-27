// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/ui.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace kagami::widgets {

/// Lines through the last samples of a few values, such as the times of a frame. The top is the
/// next round number above the highest sample.
class Graph {
public:
    struct Series {
        std::string title;
        std::uint32_t color = 0;
    };
    struct Desc {
        std::string id;
        std::string title;
        std::string unit;
        int decimals = 1;
        std::vector<Series> series;
        std::size_t samples = 240; ///< That it remembers.
        float height = 72.0F;      ///< Of the lines, in logical pixels.
    };
    Graph(render_2d::UiTree& tree, render_2d::UiNodeId parent, Desc desc);

    /// One value for each series.
    void push(std::span<const float> values);
    /// Shows what push() brought, or the values under the pointer. True if that changed.
    bool update();

private:
    void showLines();
    void showValues();

    render_2d::UiTree* tree_;
    Desc desc_;
    render_2d::UiNodeId plot_;
    render_2d::UiNodeId top_;
    std::vector<render_2d::UiNodeId> values_;
    std::vector<std::vector<float>> samples_; ///< Of each series; NaN before the first one.
    std::optional<std::size_t> over_;         ///< Sample under the pointer.
    bool stale_ = true;
};

} // namespace kagami::widgets
