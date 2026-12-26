// SPDX-License-Identifier: Apache-2.0
#include <kagami/render_2d/ui_layout.hpp>

#include <algorithm>
#include <cmath>

namespace kagami::render_2d {
namespace {

float alignOffset(UiAlign align, float space) {
    switch (align) {
    case UiAlign::Start:
    case UiAlign::Stretch:
        return 0.0F;
    case UiAlign::Center:
        return space * 0.5F;
    case UiAlign::End:
        return space;
    }
    return 0.0F;
}

struct FlexChild {
    float main = 0.0F;
    float maxMain = 0.0F;
    float weight = 0.0F;
    float cross = 0.0F;
};

FlexChild measureFlex(const UiLayoutChild& child, bool row, bool stretch, float cross) {
    const auto& s = child.style;
    const float maxWidth = std::max(s.minWidth, s.maxWidth);
    const float maxHeight = std::max(s.minHeight, s.maxHeight);
    const float width = std::clamp(!row && stretch ? cross : child.width, s.minWidth, maxWidth);
    const float height = std::clamp(row && stretch ? cross : child.height, s.minHeight, maxHeight);
    return {row ? width : height, row ? maxWidth : maxHeight, std::max(0.0F, s.grow),
            row ? height : width};
}

void distributeGrowth(std::span<FlexChild> children, float remaining) {
    // Each capped pass freezes at least one child. The uncapped pass ends redistribution.
    while (remaining > 0.0F) {
        float totalWeight = 0.0F;
        for (const auto& child : children) {
            totalWeight += child.weight;
        }
        if (totalWeight == 0.0F) {
            return;
        }
        float used = 0.0F;
        bool capped = false;
        for (auto& child : children) {
            if (child.weight <= 0.0F) {
                continue;
            }
            const float share = remaining * (child.weight / totalWeight);
            const float room = child.maxMain - child.main;
            if (share >= room) {
                child.main = child.maxMain;
                child.weight = 0.0F;
                used += room;
                capped = true;
            } else {
                child.main += share;
                used += share;
            }
        }
        if (!capped) {
            return;
        }
        remaining -= used;
    }
}

} // namespace

std::vector<UiRect> layoutUiChildren(UiRect parent, const UiStyle& style,
                                     std::span<const UiLayoutChild> children) {
    const bool row = style.direction == UiDirection::Row;
    const float horizontal = std::max(0.0F, parent.width - (2.0F * uiInsetX(style)));
    const float vertical = std::max(0.0F, parent.height - (2.0F * style.padding));
    const float main = row ? horizontal : vertical;
    const float cross = row ? vertical : horizontal;
    const float mainInset = row ? uiInsetX(style) : style.padding;
    const float crossInset = row ? style.padding : uiInsetX(style);
    std::vector<FlexChild> flex;
    flex.reserve(children.size());
    float used = 0.0F;
    for (const auto& child : children) {
        const auto& s = child.style;
        if (s.absolute) {
            continue;
        }
        if (!flex.empty()) {
            used += style.gap;
        }
        flex.push_back(measureFlex(child, row, style.crossAlign == UiAlign::Stretch, cross));
        used += flex.back().main;
    }

    distributeGrowth(flex, main - used);
    used = flex.empty() ? 0.0F : style.gap * static_cast<float>(flex.size() - 1);
    for (const auto& child : flex) {
        used += child.main;
    }
    float cursor = mainInset + alignOffset(style.mainAlign, std::max(0.0F, main - used));
    std::size_t flowIndex = 0;
    std::vector<UiRect> result;
    result.reserve(children.size());
    for (const auto& child : children) {
        if (child.style.absolute) {
            auto box = *child.style.absolute;
            box.x += parent.x;
            box.y += parent.y;
            result.push_back(box);
            continue;
        }
        const auto& size = flex[flowIndex++];
        const float side = crossInset + alignOffset(style.crossAlign, cross - size.cross);
        result.push_back(row ? UiRect{parent.x + cursor, parent.y + side, size.main, size.cross}
                             : UiRect{parent.x + side, parent.y + cursor, size.cross, size.main});
        cursor += size.main + style.gap;
    }
    return result;
}

UiRect snapUiRect(UiRect logical, float scale) {
    const float left = std::round(logical.x * scale);
    const float top = std::round(logical.y * scale);
    return {left, top, std::round((logical.x + logical.width) * scale) - left,
            std::round((logical.y + logical.height) * scale) - top};
}

UiRect intersectUiRects(UiRect a, UiRect b) {
    const float left = std::max(a.x, b.x);
    const float top = std::max(a.y, b.y);
    return {left, top, std::max(0.0F, std::min(a.x + a.width, b.x + b.width) - left),
            std::max(0.0F, std::min(a.y + a.height, b.y + b.height) - top)};
}

UiRows visibleUiRows(std::size_t count, float rowHeight, float offset, float viewportHeight) {
    if (count == 0 || rowHeight <= 0.0F || viewportHeight <= 0.0F) {
        return {};
    }
    const double start = std::max(0.0, static_cast<double>(offset));
    const double height = rowHeight;
    const auto index = [count](double row) {
        return row >= static_cast<double>(count) ? count : static_cast<std::size_t>(row);
    };
    const auto first = index(std::floor(start / height));
    if (first == count) {
        return {count, count};
    }
    const auto past = index(std::ceil((start + viewportHeight) / height));
    return {first > 0 ? first - 1 : 0, past < count ? past + 1 : count};
}

} // namespace kagami::render_2d
