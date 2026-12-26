// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/render_2d/ui_layout.hpp>

#include <cstdint>
#include <span>

namespace kagami::render_2d {

/// Icons are drawn from shapes in one color, so they are sharp at any scale and need no asset.
struct UiIconPart {
    enum class Shape : std::uint8_t {
        Line,  ///< From (x, y) to (x + width, y + height), with round ends.
        Frame, ///< The outline of `rect`, inside its edge.
        Fill,
    };
    Shape shape = Shape::Line;
    UiRect rect; ///< In a square of kUiIconGrid units.
    float radius = 0.0F;
};

inline constexpr float kUiIconGrid = 16.0F;

/// The parts outlive every node that shows them.
using UiIcon = std::span<const UiIconPart>;

} // namespace kagami::render_2d
