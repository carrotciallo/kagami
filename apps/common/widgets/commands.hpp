// SPDX-License-Identifier: Apache-2.0
#pragma once

// Where the commands of a program show besides its menus. All of them take the same MenuItems, and
// tell the id of the one that the user chose.

#include "floating.hpp"
#include "menu.hpp"

#include <kagami/platform/input.hpp>
#include <kagami/render_2d/ui.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::widgets {

/// The keys as a menu names them, for example Ctrl+Shift+P. A letter, a digit, a function key or
/// Delete.
[[nodiscard]] std::string keyText(platform::KeyCode key, render_2d::UiModifiers held);

/// Icons for the commands that are used all the time; a hint names each.
class ToolBar {
public:
    ToolBar(render_2d::UiTree& tree, render_2d::UiNodeId parent, std::string id, Hints& hints,
            const std::vector<MenuItem>& items);

    void setChecked(std::string_view item, bool checked);
    void setEnabled(std::string_view item, bool enabled);
    [[nodiscard]] std::optional<std::string> handle(const render_2d::UiEvent& event) const;

private:
    [[nodiscard]] render_2d::UiNodeId find(std::string_view item) const;

    render_2d::UiTree* tree_;
    std::string prefix_; ///< Of the ids of its buttons.
};

/// All commands in one list that typing narrows down. It lists the first hundred that fit.
class Palette {
public:
    Palette(render_2d::UiTree& tree, std::string id, const std::vector<MenuItem>& items,
            std::string placeholder, std::string nothing);

    /// Other commands from now on, as many as there are; close it before.
    void setItems(const std::vector<MenuItem>& items);
    /// In the middle of a window that is `width` logical pixels wide.
    void open(float width);
    void setChecked(std::string_view item, bool checked);
    void setEnabled(std::string_view item, bool enabled);
    /// The chosen command. Closes the palette.
    [[nodiscard]] std::optional<std::string> handle(const render_2d::UiEvent& event);

private:
    struct Item {
        MenuItem item;
        std::string words;        ///< In lower case.
        render_2d::UiNodeId node; ///< Invalid while it is not in the list.
        bool enabled = true;
        bool checked = false;
        bool found = true;
    };
    void find(std::string_view text);
    [[nodiscard]] render_2d::UiNodeId addRow(const Item& item);
    void select(std::optional<std::size_t> item);
    /// Selects the next command that can be chosen, `by` 1 or -1; the ends meet.
    void step(int by);
    [[nodiscard]] Item& known(std::string_view item);
    [[nodiscard]] std::optional<std::string> choose(const Item& item);

    render_2d::UiTree* tree_;
    std::string id_;
    render_2d::UiNodeId anchor_;
    render_2d::UiNodeId popup_;
    render_2d::UiNodeId input_;
    render_2d::UiNodeId list_;
    render_2d::UiNodeId nothing_;
    std::vector<Item> items_;
    std::optional<std::size_t> selected_;
};

} // namespace kagami::widgets
