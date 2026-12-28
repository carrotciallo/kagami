// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/ui.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::widgets {

struct MenuItem {
    std::string id;
    std::string title;
    render_2d::UiIcon icon;
    std::string key;        ///< The shortcut to show; UiTree::addShortcut() makes it work.
    bool separated = false; ///< By a line from the item above.
    std::string within;     ///< Id of an earlier item, whose menu holds this one.
    std::string also;       ///< More words that find it in a Palette.
};

/// A menu of a button, or of the right button of the pointer.
class Menu {
public:
    Menu(render_2d::UiTree& tree, std::string id, const std::vector<MenuItem>& items);

    void openBelow(render_2d::UiNodeId anchor);
    void openAtPointer();
    [[nodiscard]] bool isOpen() const;
    void setChecked(std::string_view item, bool checked);
    void setEnabled(std::string_view item, bool enabled);
    /// The item that the user chose, here or by its shortcut. Closes the menu.
    [[nodiscard]] std::optional<std::string> handle(const render_2d::UiEvent& event);
    /// Takes its nodes out of the tree. Only its destruction may follow.
    void remove();
    /// Opens the menu of an item under the pointer. True if one opened or closed.
    bool update(float seconds);

private:
    struct Item {
        std::string id;
        render_2d::UiNodeId node;
        std::size_t level = 0; ///< Index in levels_ of the menu that holds it.
        std::size_t opens = 0; ///< Index of its own menu; 0 without one.
    };
    struct Level {
        render_2d::UiNodeId popup;
        std::size_t parent = 0; ///< Item that opens it. Not of the first one.
    };
    void addLevel(std::string id, std::size_t parent);
    void addItem(const MenuItem& item);
    void openLevel(std::size_t level);
    [[nodiscard]] bool levelOpen(std::size_t level) const;
    [[nodiscard]] std::optional<std::size_t> itemUnderPointer() const;

    render_2d::UiTree* tree_;
    std::vector<Item> items_;
    std::vector<Level> levels_; ///< The first one is the menu itself.
    std::optional<std::size_t> over_;
    float rested_ = 0.0F;  ///< Seconds that the pointer has been over that item.
    bool settled_ = false; ///< Its menu has opened; Escape may close it again.
};

/// A button that shows one of many options and opens all of them.
class Select {
public:
    Select(render_2d::UiTree& tree, render_2d::UiNodeId parent, std::string id,
           const std::vector<std::string>& options, std::size_t selected);

    [[nodiscard]] std::size_t selected() const { return selected_; }
    /// `mixed`: it stands for several choices which differ, and shows none.
    void set(std::size_t selected, bool mixed = false);
    /// True if the user changed it.
    [[nodiscard]] bool handle(const render_2d::UiEvent& event);
    /// Takes its nodes out of the tree, the options too. Only its destruction may follow.
    void remove();

private:
    [[nodiscard]] std::string option(std::size_t index) const;

    render_2d::UiTree* tree_;
    std::string id_;
    std::vector<std::string> options_;
    std::size_t selected_ = 0;
    bool mixed_ = false;
    Menu menu_;
};

} // namespace kagami::widgets
