// SPDX-License-Identifier: Apache-2.0
// Paints a laid-out UiTree with the quad batcher (docs/ui.md §6.5).

#include "ui_internal.hpp"

#include <kagami/render_2d/quad_batcher.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace kagami::render_2d {
namespace {

constexpr std::uint32_t kWhite = 0xFFFFFFFFU;
constexpr std::uint32_t kBlack = 0x000000FFU;
constexpr std::uint32_t kMissingImage = 0xFF00FFFFU;
constexpr std::uint32_t kKnob = 0xF2F5FAFFU;

struct Look {
    std::uint32_t fill = 0;
    std::uint32_t border = 0;
    std::uint32_t accent = 0x4C9BFFFFU;
    float radius = 0.0F;
    float borderWidth = 0.0F;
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
            .borderWidth = paint.borderWidth.value_or(base.borderWidth)};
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

bool visible(std::uint32_t color) {
    return (color & 0xFFU) != 0;
}

bool empty(const UiRect& rect) {
    return rect.width <= 0.0F || rect.height <= 0.0F;
}

UiRect grown(const UiRect& rect, float by) {
    return {rect.x - by, rect.y - by, rect.width + (2.0F * by), rect.height + (2.0F * by)};
}

class Painter {
public:
    Painter(QuadBatcher& batcher, float scale) : batcher_(&batcher), scale_(scale) {}

    void clip(const UiRect& rect) {
        if (clip_ != rect) {
            batcher_->setClip(rect);
            clip_ = rect;
        }
    }
    void box(const UiRect& rect, float logicalRadius, std::uint32_t color) {
        if (visible(color) && !empty(rect)) {
            batcher_->rounded(rect, logicalRadius * scale_, color);
        }
    }
    void border(const UiRect& rect, float logicalRadius, std::uint32_t color, float logicalWidth) {
        if (visible(color) && !empty(rect) && logicalWidth > 0.0F) {
            batcher_->rounded(rect, logicalRadius * scale_, color, pixels(logicalWidth));
        }
    }
    /// A length of at least one whole pixel, so thin lines stay sharp.
    [[nodiscard]] float pixels(float logical) const {
        return std::max(1.0F, std::round(logical * scale_));
    }
    /// A radius that makes any box a pill.
    static constexpr float kPill = 1e6F;

    void toggle(const UiRect& rect, const Look& look, std::uint32_t fill, bool on) {
        const float width = std::min(rect.width, rect.height * 1.8F);
        box({rect.x, rect.y, width, rect.height}, kPill, on ? look.accent : fill);
        const float inset = pixels(2.0F);
        const float size = std::max(0.0F, std::min(width, rect.height) - (2.0F * inset));
        const float x = on ? rect.x + width - inset - size : rect.x + inset;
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
    void image(const UiRect& rect, const std::string& name, const UiImages& images) {
        if (const auto found = images.find(name); found != images.end()) {
            batcher_->image(rect, found->second);
        } else {
            box(rect, 0.0F, kMissingImage);
        }
    }
    void body(const UiRect& rect, const UiNodeDesc& desc, const Look& look, std::uint32_t fill,
              const UiImages& images) {
        switch (desc.kind) {
        case UiKind::Toggle:
            toggle(rect, look, fill, desc.value != 0.0F);
            return;
        case UiKind::Slider:
            slider(rect, look, fill, desc.value);
            return;
        case UiKind::Image:
            box(rect, look.radius, fill);
            image(rect, desc.image, images);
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
    void text(const UiNodeRecord& node, float x, float y, bool focused) {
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
        batcher_->text(*node.paragraph, x, y);
        if (focused && node.field->caretVisible()) {
            const auto caret = node.field->caretRect(*node.paragraph, x, y);
            batcher_->solid({static_cast<float>(caret.x), static_cast<float>(caret.y), pixels(1.0F),
                             static_cast<float>(caret.height)},
                            node.desc.textStyle.color);
        }
    }

private:
    QuadBatcher* batcher_;
    float scale_;
    std::optional<UiRect> clip_;
};

} // namespace

void UiTree::draw(QuadBatcher& batcher, const UiImages& images) const {
    Painter painter(batcher, static_cast<float>(impl_->viewport.scale));
    const UiNodeId hovered = impl_->interactive(impl_->hover);
    // Preorder, siblings in order: the reverse of the hit-test order.
    std::vector pending{impl_->root};
    while (!pending.empty()) {
        const UiNodeId id = pending.back();
        pending.pop_back();
        const UiNodeRecord* node = impl_->nodes.get(id);
        if (node == nullptr) {
            continue; // Empty tree.
        }
        pending.insert(pending.end(), node->laidOut.rbegin(), node->laidOut.rend());
        const UiRect& rect = node->pixels;
        if (empty(intersectUiRects(rect, node->clip))) {
            continue;
        }
        painter.clip(node->clip);
        const Look look = lookOf(node->desc);
        std::uint32_t fill = look.fill;
        if (id == hovered && impl_->capture == id) {
            fill = mix(fill, kBlack, 0.2F);
        } else if (id == hovered && !impl_->capture.isValid()) {
            fill = mix(fill, kWhite, 0.12F);
        }
        painter.body(rect, node->desc, look, fill, images);
        painter.border(rect, look.radius, look.border, look.borderWidth);
        if (id == impl_->focus) {
            painter.border(grown(rect, painter.pixels(2.0F)), look.radius + 2.0F, look.accent,
                           2.0F);
        }
        const auto origin = impl_->textOrigin(*node);
        painter.text(*node, origin.x, origin.y, id == impl_->focus);
    }
    batcher.setClip(std::nullopt);
}

} // namespace kagami::render_2d
