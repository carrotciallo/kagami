// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "fields.hpp"
#include "graph.hpp"
#include "table.hpp"

#include <kagami/render_2d/ui.hpp>
#include <kagami/renderer/renderer.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::app {

/// A graph of frame times over the numbers of a frame: passes, memory and residency.
class FrameStatistics {
public:
    /// Fills `parent`, which is a column with a height of its own. `title` names the times.
    /// Passes and kinds of memory keep their names of the code in either language.
    FrameStatistics(render_2d::UiTree& tree, render_2d::UiNodeId parent, const std::string& id,
                    std::string title, bool chinese = false);

    /// A frame took so long.
    void push(float milliseconds);
    /// True if the event was for it.
    bool handle(const render_2d::UiEvent& event);
    /// Shows the new numbers at once, and not after the time that it takes to read them.
    void refresh() { stale_ = true; }
    /// While it is in view, `seconds` after the last call. True after a change.
    bool update(const renderer::GpuStats& stats, double timestampPeriodNs, float seconds);

private:
    /// Rows of the table, which come under one heading.
    enum class Section : std::uint8_t { Frame, Passes, Memory, Streaming };

    [[nodiscard]] std::string_view say(std::string_view english, std::string_view chinese) const {
        return chinese_ ? chinese : english;
    }
    [[nodiscard]] std::string share(std::uint64_t used, std::uint64_t whole) const;
    void addSection(Section section, std::string_view title);
    /// Unless the filter leaves it out.
    void addRow(std::string_view name, std::string value);
    void addResidency(std::string_view name, const renderer::GpuStats::Residency& residency);
    void showRows(const renderer::GpuStats& stats, double timestampPeriodNs);

    bool chinese_;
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

} // namespace kagami::app
