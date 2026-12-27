// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace kagami::render_2d {

struct UiRect {
    float x = 0.0F;
    float y = 0.0F;
    float width = 0.0F;
    float height = 0.0F;
    friend bool operator==(const UiRect&, const UiRect&) = default;
};

enum class UiDirection : std::uint8_t { Row, Column };
enum class UiAlign : std::uint8_t { Start, Center, End, Stretch };

struct UiStyle {
    float padding = 0.0F;
    float paddingX = 0.0F; ///< More room at the left and right, on top of `padding`.
    float gap = 0.0F;
    float grow = 0.0F;
    float minWidth = 0.0F;
    float minHeight = 0.0F;
    float maxWidth = std::numeric_limits<float>::infinity();
    float maxHeight = std::numeric_limits<float>::infinity();
    UiDirection direction = UiDirection::Column;
    UiAlign mainAlign = UiAlign::Start;
    UiAlign crossAlign = UiAlign::Stretch;
    /// Positioned relative to the parent's origin, outside normal flow.
    std::optional<UiRect> absolute;
    friend bool operator==(const UiStyle&, const UiStyle&) = default;
};

/// Room at the left, and the same at the right, of the content.
[[nodiscard]] constexpr float uiInsetX(const UiStyle& style) {
    return style.padding + style.paddingX;
}

struct UiLayoutChild {
    UiStyle style;
    float width = 0.0F;
    float height = 0.0F;
};

/// Logical coordinates. Children retain their input order, including overlays.
[[nodiscard]] std::vector<UiRect> layoutUiChildren(UiRect parent, const UiStyle& style,
                                                   std::span<const UiLayoutChild> children);
/// Round edges, rather than sizes, so neighboring rectangles share snapped edges.
[[nodiscard]] UiRect snapUiRect(UiRect logical, float scale);
[[nodiscard]] UiRect intersectUiRects(UiRect a, UiRect b);

struct UiRows {
    std::size_t begin = 0;
    std::size_t end = 0;
};

/// Half-open range, with one overscan row at either edge when available.
[[nodiscard]] UiRows visibleUiRows(std::size_t count, float rowHeight, float offset,
                                   float viewportHeight);

} // namespace kagami::render_2d
