// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/ui.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace kagami::widgets {

class CheckBox {
public:
    CheckBox(render_2d::UiTree& tree, render_2d::UiNodeId parent, const std::string& id,
             std::string title, bool on);

    [[nodiscard]] bool on() const { return on_; }
    void set(bool on);
    /// True if the user changed it.
    [[nodiscard]] bool handle(const render_2d::UiEvent& event);

private:
    render_2d::UiTree* tree_;
    std::string id_;
    render_2d::UiNodeId box_;
    bool on_ = false;
};

/// One of a few options that are all in view.
class Choice {
public:
    enum class Look : std::uint8_t { Segments, Tabs };
    struct Option {
        std::string title;
        render_2d::UiIcon icon;
    };
    /// The button of option i has the id "<id>-<i>".
    Choice(render_2d::UiTree& tree, render_2d::UiNodeId parent, std::string id, Look look,
           const std::vector<Option>& options, std::size_t selected);

    [[nodiscard]] std::size_t selected() const { return selected_; }
    void set(std::size_t selected);
    /// True if the user changed it.
    [[nodiscard]] bool handle(const render_2d::UiEvent& event);

private:
    struct Cell {
        render_2d::UiNodeId button;
        render_2d::UiNodeId icon; ///< Invalid without one.
        render_2d::UiNodeId title;
        render_2d::UiNodeId line; ///< Under a tab.
    };
    render_2d::UiTree* tree_;
    std::string id_;
    Look look_;
    std::vector<Cell> cells_;
    std::size_t selected_ = 0;
};

} // namespace kagami::widgets
