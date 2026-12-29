// SPDX-License-Identifier: Apache-2.0
// Paints a laid-out UiTree with the quad batcher (docs/ui.md §6.5).

#include "ui_internal.hpp"

#include <kagami/render_2d/quad_batcher.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

namespace kagami::render_2d {
namespace {

constexpr std::uint32_t kWhite = 0xFFFFFFFFU;
constexpr std::uint32_t kBlack = 0x000000FFU;
constexpr std::uint32_t kMissingImage = 0xFF00FFFFU;
constexpr std::uint32_t kKnob = 0xF2F5FAFFU;
constexpr float kDisabled = 0.4F; ///< Opacity.

struct Look {
    std::uint32_t fill = 0;
    std::uint32_t border = 0;
    std::uint32_t accent = 0x4C9BFFFFU;
    float radius = 0.0F;
    float borderWidth = 0.0F;
    std::uint32_t hover = 0;
};

Look kindLook(UiKind kind) {
    switch (kind) {
    case UiKind::Box:
    case UiKind::Text:
    case UiKind::Image:
    case UiKind::List:
    case UiKind::Scroll:
        return {};
    case UiKind::Button:
        return {.fill = 0x2E3648FFU, .radius = 6.0F};
    case UiKind::Toggle:
    case UiKind::Slider:
        return {.fill = 0x4A5468FFU};
    case UiKind::TextField:
        return {.fill = 0x12161FFFU, .border = 0x56617AFFU, .radius = 4.0F, .borderWidth = 1.0F};
    }
    std::unreachable();
}

Look lookOf(const UiNodeDesc& desc) {
    const Look base = kindLook(desc.kind);
    const UiPaint& paint = desc.paint;
    return {.fill = paint.fill.value_or(base.fill),
            .border = paint.border.value_or(base.border),
            .accent = paint.accent.value_or(base.accent),
            .radius = paint.radius.value_or(base.radius),
            .borderWidth = paint.borderWidth.value_or(base.borderWidth),
            .hover = paint.hover.value_or(0)};
}

/// `color` moved toward `target` by `amount`, keeping its alpha.
std::uint32_t mix(std::uint32_t color, std::uint32_t target, float amount) {
    std::uint32_t out = color & 0xFFU;
    for (const unsigned shift : {8U, 16U, 24U}) {
        const auto from = static_cast<float>((color >> shift) & 0xFFU);
        const auto to = static_cast<float>((target >> shift) & 0xFFU);
        out |= static_cast<std::uint32_t>(std::lround(std::lerp(from, to, amount))) << shift;
    }
    return out;
}

/// The same with the alpha, for colors that differ in it. One without alpha takes the other's hue.
std::uint32_t blend(std::uint32_t from, std::uint32_t to, float amount) {
    const std::uint32_t start = (from & 0xFFU) == 0 ? to & ~0xFFU : from;
    const auto alpha =
        std::lerp(static_cast<float>(from & 0xFFU), static_cast<float>(to & 0xFFU), amount);
    return (mix(start, to, amount) & ~0xFFU) | static_cast<std::uint32_t>(std::lround(alpha));
}

bool shows(std::uint32_t color) {
    return (color & 0xFFU) != 0;
}

std::uint32_t fillOf(const Look& look, float hover, float press) {
    const std::uint32_t lit = shows(look.hover)
                                  ? blend(look.fill, look.hover, hover)
                                  : mix(look.fill, kWhite, 0.12F * hover * (1.0F - press));
    return mix(lit, kBlack, 0.2F * press);
}

/// Fast at first, then slower.
float ease(float t) {
    return 1.0F - ((1.0F - t) * (1.0F - t) * (1.0F - t));
}

bool empty(const UiRect& rect) {
    return rect.width <= 0.0F || rect.height <= 0.0F;
}

UiRect grown(const UiRect& rect, float by) {
    return {rect.x - by, rect.y - by, rect.width + (2.0F * by), rect.height + (2.0F * by)};
}

/// One of the three parts of a nine-slice image along one axis.
struct SlicePart {
    float at = 0.0F; ///< In framebuffer pixels, like `length`.
    float length = 0.0F;
    float uv = 0.0F;
    float uvLength = 0.0F;
};

/// `before` and `after` are pixels of the image, which has `texels` along this axis. Without room
/// for both borders, they share the length.
std::array<SlicePart, 3> sliceParts(float start, float length, float before, float after,
                                    float texels, float scale) {
    // Whole pixels, as the coverage of two quads that share a pixel leaves a seam.
    float low = std::round(before * scale);
    float high = std::round(after * scale);
    if (low + high > length) {
        low = std::round(length * low / (low + high));
        high = length - low;
    }
    const float uvLow = std::min(before / texels, 1.0F);
    const float uvHigh = std::max(1.0F - (after / texels), uvLow);
    // The stretched part samples from texel center to texel center: filtering would smear the
    // border over half a stretched texel.
    const float inset = std::min(0.5F / texels, (uvHigh - uvLow) / 2.0F);
    const float from = before > 0.0F ? uvLow + inset : uvLow;
    const float to = after > 0.0F ? uvHigh - inset : uvHigh;
    return {
        {{.at = start, .length = low, .uv = 0.0F, .uvLength = uvLow},
         {.at = start + low, .length = length - low - high, .uv = from, .uvLength = to - from},
         {.at = start + length - high, .length = high, .uv = uvHigh, .uvLength = 1.0F - uvHigh}}};
}

class Painter {
public:
    Painter(QuadBatcher& batcher, float scale) : batcher_(&batcher), scale_(scale) {}

    /// `appeared` is 1 once a node and its ancestors are there.
    void group(float appeared, float opacity) {
        if (appeared != appeared_ || opacity != opacity_) {
            constexpr float kRise = 6.0F;
            batcher_->setGroup((appeared - 1.0F) * kRise * scale_, appeared * opacity);
            appeared_ = appeared;
            opacity_ = opacity;
            clip_.reset(); // Moves with the group.
        }
    }
    void clip(const UiRect& rect) {
        if (clip_ != rect) {
            batcher_->setClip(rect);
            clip_ = rect;
        }
    }
    void box(const UiRect& rect, float logicalRadius, std::uint32_t color) {
        if (shows(color) && !empty(rect)) {
            batcher_->rounded(rect, logicalRadius * scale_, color);
        }
    }
    void gradient(const UiRect& rect, float logicalRadius, const UiGradient& colors) {
        if (shows(colors.topLeft) && !empty(rect)) {
            batcher_->gradient(rect, logicalRadius * scale_, colors);
        }
    }
    void plot(const UiRect& rect, const UiPlot& plot) {
        const std::span<const float> values = plot.values;
        const float width = plot.width * scale_;
        // Lines at 0 and 1 stay inside.
        const UiRect inner = grown(rect, -width / 2.0F);
        const float step =
            inner.width / static_cast<float>(std::max<std::size_t>(values.size(), 2) - 1);
        const auto gap = [&](std::size_t i) { return i >= values.size() || std::isnan(values[i]); };
        const auto x = [&](std::size_t i) { return inner.x + (static_cast<float>(i) * step); };
        const auto y = [&](std::size_t i) {
            return inner.y + ((1.0F - std::clamp(values[i], 0.0F, 1.0F)) * inner.height);
        };
        for (std::size_t i = 0; i < values.size(); ++i) {
            const bool ends = gap(i + 1);
            if (gap(i) || (ends && i > 0 && !gap(i - 1))) {
                continue; // The line before ends here.
            }
            const std::size_t to = ends ? i : i + 1;
            batcher_->line(x(i), y(i), x(to), y(to), width, plot.color);
        }
    }
    void border(const UiRect& rect, float logicalRadius, std::uint32_t color, float logicalWidth) {
        if (shows(color) && !empty(rect) && logicalWidth > 0.0F) {
            batcher_->rounded(rect, logicalRadius * scale_, color, pixels(logicalWidth));
        }
    }
    /// A length of at least one whole pixel, so thin lines stay sharp.
    [[nodiscard]] float pixels(float logical) const {
        return std::max(1.0F, std::round(logical * scale_));
    }
    /// A radius that makes any box a pill.
    static constexpr float kPill = 1e6F;

    void shadow(const UiRect& rect, float logicalRadius, const UiShadow& shadow) {
        if (shows(shadow.color)) {
            batcher_->shadow({rect.x, rect.y + (shadow.offsetY * scale_), rect.width, rect.height},
                             logicalRadius * scale_, shadow.blur * scale_, shadow.color);
        }
    }
    void icon(const UiRect& rect, UiIcon icon, float logicalSize, std::uint32_t color) {
        constexpr float kStroke = 1.25F; // In units of the grid.
        const float unit = logicalSize * scale_ / kUiIconGrid;
        const float left = std::round(rect.x + ((rect.width - (logicalSize * scale_)) / 2.0F));
        const float top = std::round(rect.y + ((rect.height - (logicalSize * scale_)) / 2.0F));
        for (const UiIconPart& part : icon) {
            const float x = left + (part.rect.x * unit);
            const float y = top + (part.rect.y * unit);
            const float width = part.rect.width * unit;
            const float height = part.rect.height * unit;
            switch (part.shape) {
            case UiIconPart::Shape::Line:
                batcher_->line(x, y, x + width, y + height, kStroke * unit, color);
                break;
            case UiIconPart::Shape::Frame:
                batcher_->rounded({x, y, width, height}, part.radius * unit, color, kStroke * unit);
                break;
            case UiIconPart::Shape::Fill:
                batcher_->rounded({x, y, width, height}, part.radius * unit, color);
                break;
            }
        }
    }
    void thumb(const UiNodeRecord& node, bool held) {
        if (const auto bar = uiScrollBar(node, scale_)) {
            box(bar->thumb, kPill, mix(bar->color, kWhite, held ? 0.25F : 0.0F));
        }
    }

    void toggle(const UiRect& rect, const Look& look, std::uint32_t fill, float on) {
        const float width = std::min(rect.width, rect.height * 1.8F);
        box({rect.x, rect.y, width, rect.height}, kPill, blend(fill, look.accent, on));
        const float inset = pixels(2.0F);
        const float size = std::max(0.0F, std::min(width, rect.height) - (2.0F * inset));
        const float x = rect.x + inset + (on * (width - (2.0F * inset) - size));
        box({x, rect.y + inset, size, size}, kPill, kKnob);
    }
    void slider(const UiRect& rect, const Look& look, std::uint32_t fill, float value) {
        const float height = std::min(pixels(4.0F), rect.height);
        const float y = rect.y + std::round((rect.height - height) / 2.0F);
        box({rect.x, y, rect.width, height}, kPill, fill);
        box({rect.x, y, rect.width * value, height}, kPill, look.accent);
        // Centered where the pointer sets this value, but inside the node.
        const float size = std::min({rect.height, rect.width, pixels(16.0F)});
        const float x = std::clamp((rect.width * value) - (size / 2.0F), 0.0F, rect.width - size);
        box({rect.x + x, rect.y + ((rect.height - size) / 2.0F), size, size}, kPill, kKnob);
    }
    void image(const UiRect& rect, const UiNodeDesc& desc) {
        const UiImage* image = batcher_->images().find(desc.image);
        if (image == nullptr) {
            box(rect, 0.0F, kMissingImage);
            return;
        }
        const UiSlice& slice = desc.slice;
        const auto columns = sliceParts(rect.x, rect.width, slice.left, slice.right,
                                        static_cast<float>(image->width), scale_);
        const auto rows = sliceParts(rect.y, rect.height, slice.top, slice.bottom,
                                     static_cast<float>(image->height), scale_);
        for (const SlicePart& row : rows) {
            for (const SlicePart& column : columns) {
                batcher_->image({column.at, row.at, column.length, row.length}, image->texture,
                                {column.uv, row.uv, column.uvLength, row.uvLength});
            }
        }
    }
    void body(const UiRect& rect, const UiNodeRecord& node, const Look& look, std::uint32_t fill) {
        if (const auto& gradient = node.desc.paint.gradient) {
            this->gradient(rect, look.radius, *gradient);
        } else {
            kind(rect, node, look, fill);
        }
        for (const UiPlot& plot : node.desc.plots) {
            this->plot(rect, plot);
        }
        for (const UiLine& line : node.desc.lines) {
            batcher_->line(rect.x + (line.fromX * scale_), rect.y + (line.fromY * scale_),
                           rect.x + (line.toX * scale_), rect.y + (line.toY * scale_),
                           line.width * scale_, line.color);
        }
    }
    /// What the kind of a node looks like.
    void kind(const UiRect& rect, const UiNodeRecord& node, const Look& look, std::uint32_t fill) {
        const UiNodeDesc& desc = node.desc;
        switch (desc.kind) {
        case UiKind::Toggle:
            toggle(rect, look, fill, desc.transition > 0.0F ? ease(node.on) : desc.value);
            return;
        case UiKind::Slider:
            slider(rect, look, fill, desc.value);
            return;
        case UiKind::Image:
            box(rect, look.radius, fill);
            image(rect, desc);
            return;
        case UiKind::Box:
        case UiKind::Text:
        case UiKind::Button:
        case UiKind::TextField:
        case UiKind::List:
        case UiKind::Scroll:
            box(rect, look.radius, fill);
            return;
        }
    }
    /// The paragraph with its top-left corner at (x, y), and the caret of a focused text field.
    void text(const UiNodeRecord& node, float x, float y, std::uint32_t accent, bool focused) {
        if (!node.paragraph) {
            return;
        }
        if (!node.field) {
            batcher_->text(*node.paragraph, x, y);
            return;
        }
        // Lines scrolled out stop at the padding above and below; the caret after a full line may
        // reach into the padding beside it.
        const UiRect& box = node.pixels;
        const float inset = std::floor(node.desc.style.padding * scale_);
        clip(intersectUiRects(node.clip,
                              {box.x, box.y + inset, box.width, box.height - (2.0F * inset)}));
        if (focused) {
            selection(*node.paragraph, node.field->selection(), x, y, (accent & ~0xFFU) | 0x59U);
        }
        batcher_->text(node.placeholder ? *node.placeholder : *node.paragraph, x, y);
        if (focused && node.field->caretVisible()) {
            const auto caret = node.field->caretRect(*node.paragraph, x, y);
            batcher_->solid({static_cast<float>(caret.x), static_cast<float>(caret.y), pixels(1.0F),
                             static_cast<float>(caret.height)},
                            node.desc.textStyle.color);
        }
    }

private:
    void selection(const TextLayout& paragraph, std::pair<std::size_t, std::size_t> bytes, float x,
                   float y, std::uint32_t color) {
        const auto [begin, end] = bytes;
        for (const TextLayoutLine& line : paragraph.lines) {
            float left = std::numeric_limits<float>::max();
            float right = std::numeric_limits<float>::lowest();
            for (const CaretStop& stop : line.carets) {
                if (stop.byteOffset >= begin && stop.byteOffset <= end) {
                    left = std::min(left, stop.x);
                    right = std::max(right, stop.x);
                }
            }
            if (begin != end && right > left) {
                batcher_->solid({x + left, std::round(y + line.baselineY - line.metrics.ascent),
                                 right - left, line.metrics.ascent + line.metrics.descent},
                                color);
            }
        }
    }

    QuadBatcher* batcher_;
    float scale_;
    float appeared_ = 1.0F;
    float opacity_ = 1.0F;
    std::optional<UiRect> clip_;
};

} // namespace

std::optional<UiScrollBar> uiScrollBar(const UiNodeRecord& node, float scale) {
    const float shown = node.logical.height;
    const std::uint32_t color = node.desc.paint.thumb.value_or(0);
    if (!shows(color) || node.contentHeight <= shown) {
        return std::nullopt;
    }
    const auto pixels = [scale](float logical) {
        return std::max(1.0F, std::round(logical * scale));
    };
    const float width = pixels(4.0F);
    const float inset = pixels(2.0F);
    const UiRect& box = node.pixels;
    const float track = box.height - (2.0F * inset);
    const float height =
        std::min(std::max(track * shown / node.contentHeight, pixels(24.0F)), track);
    const float top = box.y + inset;
    const float at = node.scroll / (node.contentHeight - shown);
    return UiScrollBar{
        .thumb = {box.x + box.width - width - inset, top + ((track - height) * at), width, height},
        .top = top,
        .travel = track - height,
        .color = color};
}

void UiTree::Impl::animate(UiNodeId id) {
    const auto* node = nodes.get(id);
    if (node != nullptr && node->desc.transition > 0.0F && !std::ranges::contains(moving, id)) {
        moving.push_back(id);
    }
}

UiNodeId UiTree::Impl::hoveredNode() const {
    const UiNodeId id = interactive(hover);
    return !capture.isValid() || capture == id ? id : UiNodeId{};
}

UiNodeId UiTree::Impl::pressedNode() const {
    // A drag goes on beside the node.
    return dragging || interactive(hover) == capture ? capture : UiNodeId{};
}

bool UiTree::advance(float seconds) {
    const UiNodeId hovered = impl_->hoveredNode();
    const UiNodeId pressed = impl_->pressedNode();
    bool changed = false;
    if (hovered != impl_->shownHover || pressed != impl_->shownPress) {
        for (const UiNodeId id : {hovered, pressed, impl_->shownHover, impl_->shownPress}) {
            impl_->animate(id);
        }
        impl_->shownHover = hovered;
        impl_->shownPress = pressed;
        changed = true;
    }
    changed = changed || !impl_->moving.empty();
    std::erase_if(impl_->moving, [&](UiNodeId id) {
        auto* node = impl_->nodes.get(id);
        if (node == nullptr) {
            return true;
        }
        const float step = seconds / node->desc.transition;
        const auto move = [step](float& value, float target) {
            value = std::clamp(target, value - step, value + step);
            return value == target;
        };
        const bool hover = move(node->hovered, id == hovered ? 1.0F : 0.0F);
        const bool press = move(node->pressed, id == pressed ? 1.0F : 0.0F);
        const bool appear = move(node->appeared, 1.0F);
        const bool on = move(node->on, node->desc.value);
        return hover && press && appear && on;
    });
    return changed;
}

void UiTree::draw(QuadBatcher& batcher) const {
    Painter painter(batcher, static_cast<float>(impl_->viewport.scale));
    const UiNodeId hovered = impl_->hoveredNode();
    const UiNodeId pressed = impl_->pressedNode();
    struct Visit {
        UiNodeId id;
        float appeared;
        float opacity;
        bool thumb = false; ///< Only this part, which lies over the children.
    };
    // Preorder, siblings in order: the reverse of the hit-test order.
    std::vector pending{Visit{.id = impl_->root, .appeared = 1.0F, .opacity = 1.0F}};
    while (!pending.empty()) {
        const auto [id, above, holder, thumb] = pending.back();
        pending.pop_back();
        const UiNodeRecord* node = impl_->nodes.get(id);
        if (node == nullptr) {
            continue; // Empty tree.
        }
        if (thumb) {
            painter.group(above, holder);
            painter.clip(node->clip);
            painter.thumb(*node, id == impl_->capture);
            continue;
        }
        const float appeared = above * ease(node->appeared);
        const float opacity = node->desc.enabled ? holder : kDisabled;
        if (node->desc.paint.thumb) {
            pending.push_back({.id = id, .appeared = appeared, .opacity = opacity, .thumb = true});
        }
        for (const UiNodeId child : node->laidOut | std::views::reverse) {
            pending.push_back({.id = child, .appeared = appeared, .opacity = opacity});
        }
        const UiRect& rect = node->pixels;
        if (empty(intersectUiRects(rect, node->clip))) {
            continue;
        }
        painter.group(appeared, opacity);
        painter.clip(node->clip);
        const Look look = lookOf(node->desc);
        const bool moves = node->desc.transition > 0.0F;
        const float press = moves ? ease(node->pressed) : static_cast<float>(id == pressed);
        const float hover = moves ? ease(node->hovered) : static_cast<float>(id == hovered);
        const std::uint32_t fill = fillOf(look, hover, press);
        painter.shadow(rect, look.radius, node->desc.shadow);
        painter.body(rect, *node, look, fill);
        const bool focused = id == impl_->focus;
        const bool ring = focused && impl_->ring;
        painter.border(rect, look.radius,
                       focused && !ring && node->field ? look.accent : look.border,
                       look.borderWidth);
        if (ring || id == impl_->target) {
            // The gap keeps it apart from a fill of its own color.
            painter.border(grown(rect, painter.pixels(3.0F)), look.radius + 3.0F, look.accent,
                           2.0F);
        }
        painter.icon(rect, node->desc.icon, node->desc.iconSize, node->desc.textStyle.color);
        const auto origin = impl_->textOrigin(*node);
        painter.text(*node, origin.x, origin.y, look.accent, focused);
    }
    painter.group(1.0F, 1.0F);
    batcher.setClip(std::nullopt);
}

} // namespace kagami::render_2d
