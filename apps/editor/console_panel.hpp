// SPDX-License-Identifier: Apache-2.0
#pragma once

// What the engine, the cooker, the scripts and the game have to say, newest last. A line that
// names a file opens it in another program.

#include "actions.hpp"
#include "floating.hpp"
#include "labels.hpp"
#include "table.hpp"

#include <kagami/core/log.hpp>
#include <kagami/render_2d/ui.hpp>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace kagami::editor {

class ConsolePanel {
public:
    struct Line {
        LogLevel level = LogLevel::Info;
        std::string source; ///< Who says it.
        std::string text;
        std::filesystem::path file; ///< That it is about, if any.
        std::uint32_t line = 0;     ///< In `file`; 0 is none.
        std::uint32_t times = 1;    ///< That it was said lately.
    };
    /// It forgets the oldest ones.
    static constexpr std::size_t kMostLines = 5000;

    /// Fills `parent`, which is a column with a height of its own.
    ConsolePanel(render_2d::UiTree& tree, render_2d::UiNodeId parent, widgets::Hints& hints,
                 Language language);

    void add(Line line);
    void clear();
    [[nodiscard]] std::size_t size() const { return lines_.size(); }
    /// True if the event was for the panel.
    bool handle(const render_2d::UiEvent& event);
    /// Before each UiTree::layout(). True after a change.
    bool update();
    [[nodiscard]] std::vector<Action> takeActions() { return std::exchange(actions_, {}); }

private:
    void showRows();

    render_2d::UiTree* tree_;
    std::deque<Line> lines_;
    std::uint64_t first_ = 1; ///< The key of the oldest line.
    bool infos_ = true;
    bool stale_ = false;
    std::unique_ptr<widgets::Table> rows_;
    std::vector<Action> actions_;
};

} // namespace kagami::editor
