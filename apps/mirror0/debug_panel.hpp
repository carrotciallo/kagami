// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "dock.hpp"
#include "fields.hpp"
#include "graph.hpp"
#include "table.hpp"

#include <kagami/platform/window.hpp>
#include <kagami/render_2d/ui.hpp>
#include <kagami/renderer/renderer.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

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
    /// Rows of the table, which come under one heading.
    enum class Section : std::uint8_t { Frame, Passes, Memory, Streaming };

    [[nodiscard]] bool visible() const;
    [[nodiscard]] render_2d::UiNodeId addContent();
    void handleEvents();
    void addSection(Section section, std::string title);
    /// Unless the filter leaves it out.
    void addRow(std::string_view name, std::string value);
    void addResidency(std::string_view name, const renderer::GpuStats::Residency& residency);
    void showRows(const renderer::GpuStats& stats, double timestampPeriodNs);

    render_2d::UiTree tree_;
    render_2d::UiNodeId root_;
    widgets::Dock dock_;
    render_2d::UiNodeId content_;
    widgets::Graph graph_;
    widgets::SearchField filter_;
    widgets::Table table_;
    std::vector<widgets::Table::Row> rows_; ///< For the table, while they come together.
    std::uint64_t nextKey_ = 0;
    std::vector<float> frameMs_; ///< The last ones, oldest first.
    float shownFor_ = 0.0F;      ///< Seconds that the table has had its numbers.
    bool stale_ = true;
};

} // namespace kagami::mirror0
