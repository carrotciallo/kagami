// SPDX-License-Identifier: Apache-2.0
#pragma once

// What the user can do: one table for the menus, the tool bar, the palette and the shortcuts.

#include <kagami/platform/window.hpp>
#include <kagami/render_2d/ui.hpp>

#include <cstdint>
#include <span>
#include <string_view>

namespace kagami::editor {

struct Command {
    std::string_view id;
    std::string_view english;
    std::string_view chinese;
    render_2d::UiIcon icon;
    platform::KeyCode key = platform::KeyCode::Unknown;
    render_2d::UiModifiers held;
    enum class Menu : std::uint8_t { File, Edit, Create, Play, View } menu = Menu::View;
    bool context = false; ///< Also in the menu of an entity.
    bool tool = false;    ///< Also in the tool bar.
    bool separated = false;
    std::string_view within; ///< Its menu; without a key or an icon, only the title of one.
};

/// In the order of the menus. The icons are ready only once the program runs.
[[nodiscard]] std::span<const Command> commandTable();

} // namespace kagami::editor
