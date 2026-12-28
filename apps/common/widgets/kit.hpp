// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "theme.hpp"

#include <kagami/render_2d/ui.hpp>

#include <cstdint>
#include <string>

namespace kagami::widgets {

enum class ButtonLook : std::uint8_t {
    Normal,
    Primary, ///< What most people want; one at most in a group.
    Danger,  ///< Loses work.
    Quiet    ///< Without a frame.
};

/// Adds nodes in the look of the theme. What they do comes as events of the tree with their ids.
class Kit {
public:
    explicit Kit(render_2d::UiTree& tree) : tree_(&tree) {}
    render_2d::UiNodeId add(render_2d::UiNodeId parent, render_2d::UiNodeDesc desc);
    render_2d::UiNodeId text(render_2d::UiNodeId parent, std::string id, std::string text,
                             std::uint32_t color = theme::kText, float width = 0.0F);
    /// Text whose digits line up with those of the rows above and below.
    render_2d::UiNodeId number(render_2d::UiNodeId parent, std::string id, std::string text,
                               std::uint32_t color = theme::kText, float width = 0.0F);
    render_2d::UiNodeId icon(render_2d::UiNodeId parent, std::string id, render_2d::UiIcon icon,
                             std::uint32_t color = theme::kSecondary);
    /// A button without a frame that takes children in a row.
    render_2d::UiNodeId row(render_2d::UiNodeId parent, std::string id, float height = theme::kRow);
    /// Of a row(), for example while its menu is open; 0 is none.
    void setRowFill(render_2d::UiNodeId row, std::uint32_t fill);
    render_2d::UiNodeId button(render_2d::UiNodeId parent, const std::string& id, std::string title,
                               ButtonLook look = ButtonLook::Normal, render_2d::UiIcon icon = {});
    /// Without a title; Hints say what it does.
    render_2d::UiNodeId iconButton(render_2d::UiNodeId parent, const std::string& id,
                                   render_2d::UiIcon icon);
    /// For what takes effect at once; a CheckBox is for a choice in a form.
    render_2d::UiNodeId toggle(render_2d::UiNodeId parent, std::string id, bool on);
    /// Of a value from 0 to 1.
    render_2d::UiNodeId slider(render_2d::UiNodeId parent, std::string id, float value);
    render_2d::UiNodeId field(render_2d::UiNodeId parent, std::string id, std::string text,
                              std::string placeholder = {});
    /// Marks the text of a field as one that cannot be used.
    void setInvalid(render_2d::UiNodeId field, bool invalid);
    /// Takes the room that is left in a row or column.
    void spacer(render_2d::UiNodeId parent, std::string id);
    /// A hidden child of the root, to open as a popup.
    render_2d::UiNodeId floating(std::string id, render_2d::UiNodeDesc desc);

private:
    render_2d::UiTree* tree_;
};

} // namespace kagami::widgets
