// SPDX-License-Identifier: Apache-2.0
#include "ui_internal.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <cmath>
#include <ranges>

namespace kagami::render_2d {

float uiTextHeight(const TextLayout& paragraph) {
    if (paragraph.lines.empty()) {
        return 0.0F;
    }
    const auto& line = paragraph.lines.back();
    return line.baselineY + line.metrics.descent;
}

bool uiShowsText(const UiNodeDesc& desc) {
    return desc.kind == UiKind::Text || desc.kind == UiKind::TextField ||
           (desc.kind == UiKind::Button && !desc.text.empty());
}

std::optional<TextLayout> UiTree::Impl::shape(const UiNodeRecord& node, float widthPx) const {
    if (fallback.empty()) {
        return std::nullopt;
    }
    const auto scale = static_cast<float>(viewport.scale);
    const TextStyle base = node.desc.textStyle;
    std::vector<TextStyleRun> runs;
    // Supply scaled styles for gaps as well as overrides (paragraph defaults to 16 px).
    const auto add = [&](std::uint32_t begin, std::uint32_t end, TextStyle style,
                         std::span<const FontId> chain) {
        if (begin < end) {
            style.pixelSize *= scale;
            runs.push_back(TextStyleRun{begin, end, style, chain});
        }
    };
    std::string text;
    std::uint32_t begin = 0;
    if (node.field) {
        UiFieldDisplay shown = node.field->display();
        TextStyle preedit = base;
        preedit.underline = true;
        add(0, shown.preeditBegin, base, {});
        add(shown.preeditBegin, shown.preeditEnd, preedit, {});
        begin = shown.preeditEnd;
        text = std::move(shown.text);
    } else {
        text = node.desc.text;
        for (const auto& run : node.desc.textRuns) {
            if (run.end <= text.size()) {
                add(begin, run.begin, base, {});
                add(run.begin, run.end, run.style, run.fallback);
                begin = run.end;
            }
        }
    }
    const auto size = static_cast<std::uint32_t>(text.size());
    add(begin, size, base, {});
    std::vector<FontId> chain;
    if (node.desc.font) {
        chain.push_back(*node.desc.font);
    }
    chain.insert(chain.end(), fallback.begin(), fallback.end());
    auto result =
        layoutParagraph(*fonts, chain, runs, text, std::max(1.0F, widthPx),
                        node.desc.kind == UiKind::Button ? TextAlign::Center : node.desc.textAlign,
                        node.field ? 0 : node.desc.maxLines);
    if (!result) {
        return std::nullopt;
    }
    if (size == 0 && !result->lines.empty()) {
        auto& line = result->lines.front();
        line.metrics = fonts->metrics(chain.front(), base.pixelSize * scale);
        line.baselineY = line.metrics.ascent;
    }
    return std::move(*result);
}

void UiTree::Impl::ensureShaped(UiNodeRecord& node, float widthPx) {
    const float clamped = std::max(1.0F, widthPx);
    if (node.shapedScale > 0.0 && node.shapedScale == viewport.scale &&
        node.shapedWidthPx == clamped) {
        return;
    }
    node.paragraph = shape(node, clamped);
    node.placeholder.reset();
    if (node.field && !node.desc.placeholder.empty() && node.field->display().text.empty()) {
        UiNodeRecord hint{.desc = {.kind = UiKind::Text,
                                   .text = node.desc.placeholder,
                                   .textStyle = node.desc.textStyle,
                                   .font = node.desc.font,
                                   .maxLines = 1}};
        hint.desc.textStyle.color = node.desc.placeholderColor;
        node.placeholder = shape(hint, clamped);
    }
    node.shapedScale = viewport.scale;
    node.shapedWidthPx = clamped;
    ++shapes;
}

void UiTree::Impl::refreshText(UiNodeRecord& node) {
    const float inset = uiInsetX(node.desc.style) * static_cast<float>(viewport.scale);
    ensureShaped(node, node.pixels.width - (inset * 2.0F));
    revealCaret(node);
}

void UiTree::Impl::revealCaret(UiNodeRecord& node) const {
    if (!node.field || !node.paragraph) {
        return;
    }
    const float inset = node.desc.style.padding * static_cast<float>(viewport.scale);
    const float visible = std::max(0.0F, node.pixels.height - (inset * 2.0F));
    const auto caret = node.field->caretRect(*node.paragraph, 0.0F, 0.0F);
    const auto top = static_cast<float>(caret.y);
    const auto height = static_cast<float>(caret.height);
    const float end = std::max(0.0F, std::ceil(uiTextHeight(*node.paragraph)) - visible);
    // The top of a line taller than the box wins over its bottom.
    node.textScroll = std::min(std::max(node.textScroll, top + height - visible), top);
    node.textScroll = std::clamp(node.textScroll, 0.0F, end);
}

UiTree::Impl::Origin UiTree::Impl::textOrigin(const UiNodeRecord& node) const {
    const auto scale = static_cast<float>(viewport.scale);
    const float inset = node.desc.style.padding * scale;
    const float left = node.pixels.x + (uiInsetX(node.desc.style) * scale);
    if (node.desc.kind == UiKind::Button && node.paragraph) {
        return {left,
                node.pixels.y + ((node.pixels.height - uiTextHeight(*node.paragraph)) / 2.0F)};
    }
    return {left, node.pixels.y + inset - node.textScroll};
}

void UiTree::Impl::visitLayout(UiNodeId id, UiRect logical, UiRect clip) {
    std::vector pending{Placement{id, logical, clip}};
    while (!pending.empty()) {
        const auto entry = pending.back();
        pending.pop_back();
        arrange(entry, pending);
    }
}

void UiTree::Impl::arrange(Placement entry, std::vector<Placement>& pending) {
    auto& node = *nodes.get(entry.id);
    if (node.laidOutScale == viewport.scale && !node.dirty && node.logical == entry.logical &&
        node.clip == entry.clip) {
        return;
    }
    ++visits;
    node.logical = entry.logical;
    node.pixels = snapUiRect(entry.logical, static_cast<float>(viewport.scale));
    node.clip = entry.clip;
    node.dirty = false;
    node.laidOutScale = viewport.scale;
    node.laidOut.clear();
    const auto kind = node.desc.kind;
    if (uiShowsText(node.desc)) {
        refreshText(node);
        textStateDirty = textStateDirty || (entry.id == focus && node.field.has_value());
    } else {
        node.paragraph.reset();
        node.shapedScale = 0.0;
    }
    node.contentHeight = entry.logical.height;
    if (node.children.empty()) {
        return;
    }
    if (kind == UiKind::List) {
        placeList(node, intersectUiRects(node.clip, node.pixels), pending);
    } else {
        const auto clip =
            kind == UiKind::Scroll ? intersectUiRects(node.clip, node.pixels) : node.clip;
        placeFlow(node, clip, pending);
    }
}

void UiTree::Impl::placeList(UiNodeRecord& node, UiRect childClip,
                             std::vector<Placement>& pending) const {
    const auto logical = node.logical;
    const float rowHeight = std::max(1.0F, node.desc.rowHeight);
    const float inset = node.desc.style.padding;
    const float insetX = uiInsetX(node.desc.style);
    const float viewportHeight = std::max(0.0F, logical.height - (inset * 2.0F));
    node.contentHeight = (static_cast<float>(node.children.size()) * rowHeight) + (inset * 2.0F);
    node.scroll = std::min(node.scroll, std::max(0.0F, node.contentHeight - logical.height));
    const auto visible =
        visibleUiRows(node.children.size(), rowHeight, node.scroll, viewportHeight);
    for (std::size_t i = visible.begin; i < visible.end; ++i) {
        const auto child = node.children[i];
        if (!nodes.get(child)->desc.shown) {
            continue; // Its row stays empty.
        }
        const float rowTop = static_cast<float>(i) * rowHeight;
        const UiRect box{logical.x + insetX, logical.y + inset + rowTop - node.scroll,
                         std::max(0.0F, logical.width - (insetX * 2.0F)), rowHeight};
        node.laidOut.push_back(child);
        pending.push_back(Placement{child, box, childClip});
    }
}

UiLayoutChild UiTree::Impl::measureText(UiNodeRecord& node, float available) {
    const auto& desc = node.desc;
    UiLayoutChild size{desc.style, desc.width, desc.height};
    if (!uiShowsText(desc) || (size.width > 0.0F && size.height > 0.0F)) {
        return size;
    }
    const auto scale = static_cast<float>(viewport.scale);
    const float inset = desc.style.padding * 2.0F;
    const float insetX = uiInsetX(desc.style) * 2.0F;
    const float width = std::min(size.width > 0.0F ? size.width : available, desc.style.maxWidth);
    ensureShaped(node, (width - insetX) * scale);
    if (node.paragraph) {
        if (size.width == 0.0F) {
            for (const auto& line : node.paragraph->lines) {
                size.width = std::max(size.width, line.width);
            }
            // Snapping both edges can take almost a pixel, which must not wrap the text again.
            size.width = ((std::ceil(size.width) + 1.0F) / scale) + insetX;
        }
        if (size.height == 0.0F) {
            size.height = (uiTextHeight(*node.paragraph) / scale) + inset;
        }
    }
    return size;
}

UiLayoutChild UiTree::Impl::measureContent(const UiNodeRecord& node) const {
    const auto& style = node.desc.style;
    const bool row = style.direction == UiDirection::Row;
    float main = 0.0F;
    float cross = 0.0F;
    bool first = true;
    for (const auto id : node.children) {
        const auto& record = *nodes.get(id);
        if (record.desc.style.absolute || !record.desc.shown) {
            continue;
        }
        const auto& child = record.measured.size;
        const auto& limits = child.style;
        const float width =
            std::clamp(child.width, limits.minWidth, std::max(limits.minWidth, limits.maxWidth));
        const float height = std::clamp(child.height, limits.minHeight,
                                        std::max(limits.minHeight, limits.maxHeight));
        main += (first ? 0.0F : style.gap) + (row ? width : height);
        cross = std::max(cross, row ? height : width);
        first = false;
    }
    UiLayoutChild size{style, node.desc.width, node.desc.height};
    const float inset = style.padding * 2.0F;
    if (size.width == 0.0F) {
        size.width = (row ? main : cross) + (uiInsetX(style) * 2.0F);
    }
    if (size.height == 0.0F) {
        size.height = (row ? cross : main) + inset;
    }
    return size;
}

UiLayoutChild UiTree::Impl::measure(UiNodeId id, float available) {
    struct Item {
        UiNodeRecord* node;
        float available;
        bool content; ///< Takes a size from its children.
    };
    std::vector<Item> items;
    const auto push = [&](UiNodeId item, float width) {
        auto& node = *nodes.get(item);
        if (node.measured.scale == viewport.scale && node.measured.available == width) {
            return;
        }
        const auto& desc = node.desc;
        const bool sized = desc.width > 0.0F && desc.height > 0.0F;
        const bool scrolls =
            desc.kind == UiKind::List ||
            (desc.kind == UiKind::Scroll && !std::ranges::contains(popups, item, &Popup::id));
        items.push_back(
            {&node, width, !sized && !scrolls && !uiShowsText(desc) && !node.children.empty()});
    };
    // Widths go down from parents to children, then sizes come back up.
    push(id, available);
    std::size_t next = 0;
    while (next < items.size()) { // push() grows it.
        const Item item = items[next++];
        if (!item.content) {
            continue;
        }
        const auto& desc = item.node->desc;
        const float width =
            desc.width > 0.0F ? desc.width : std::min(item.available, desc.style.maxWidth);
        for (const auto child : item.node->children) {
            const auto& childNode = *nodes.get(child);
            if (childNode.desc.shown && !childNode.desc.style.absolute) {
                push(child, std::max(0.0F, width - (uiInsetX(desc.style) * 2.0F)));
            }
        }
    }
    for (const Item& item : std::views::reverse(items)) {
        item.node->measured = {.available = item.available,
                               .scale = viewport.scale,
                               .size = item.content ? measureContent(*item.node)
                                                    : measureText(*item.node, item.available)};
    }
    return nodes.get(id)->measured.size;
}

void UiTree::Impl::placeFlow(UiNodeRecord& node, UiRect childClip,
                             std::vector<Placement>& pending) {
    auto flow = node.desc.style;
    const auto logical = node.logical;
    const bool scrollable = node.desc.kind == UiKind::Scroll;
    const float innerWidth = std::max(0.0F, logical.width - (uiInsetX(flow) * 2.0F));
    std::vector<UiLayoutChild> children;
    children.reserve(node.children.size());
    for (const auto child : node.children) {
        const auto& childNode = *nodes.get(child);
        if (!childNode.desc.shown || std::ranges::contains(popups, child, &Popup::id)) {
            continue;
        }
        node.laidOut.push_back(child);
        children.push_back(
            childNode.desc.style.absolute
                ? UiLayoutChild{childNode.desc.style, childNode.desc.width, childNode.desc.height}
                : measure(child, innerWidth));
    }
    if (scrollable) {
        flow.direction = UiDirection::Column;
        flow.mainAlign = UiAlign::Start;
    }
    const auto rects = layoutUiChildren(logical, flow, children);
    if (scrollable) {
        for (const auto& child : rects) {
            node.contentHeight =
                std::max(node.contentHeight, child.y + child.height - logical.y + flow.padding);
        }
        node.scroll = std::min(node.scroll, node.contentHeight - logical.height);
    }
    for (std::size_t i = 0; i < rects.size(); ++i) {
        auto position = rects[i];
        if (scrollable) {
            position.y -= node.scroll;
        }
        pending.push_back(Placement{node.laidOut[i], position, childClip});
    }
}

void UiTree::layout(platform::ResizeEvent viewport) {
    KAGAMI_ASSERT(viewport.scale > 0.0, "content scale must be positive");
    impl_->viewport = viewport;
    impl_->visits = 0;
    impl_->shapes = 0;
    if (!impl_->root.isValid()) {
        return;
    }
    const auto width = static_cast<float>(viewport.width);
    const auto height = static_cast<float>(viewport.height);
    const auto scale = static_cast<float>(viewport.scale);
    impl_->visitLayout(impl_->root, {0, 0, width / scale, height / scale}, {0, 0, width, height});
    impl_->layoutPopups();
}

std::optional<UiRect> UiTree::Impl::pixelsOf(UiNodeId id) const {
    const auto* node = nodes.get(id);
    if (node == nullptr || node->pixels.width <= 0.0F || node->pixels.height <= 0.0F) {
        return std::nullopt;
    }
    for (auto child = id; child != root;) {
        const auto* current = nodes.get(child);
        if (!std::ranges::contains(nodes.get(current->parent)->laidOut, child)) {
            return std::nullopt;
        }
        child = current->parent;
    }
    return node->pixels;
}

bool UiTree::Impl::visible(UiNodeId id) const {
    const auto pixels = pixelsOf(id);
    if (!pixels) {
        return false;
    }
    const auto shown = intersectUiRects(*pixels, nodes.get(id)->clip);
    return shown.width > 0.0F && shown.height > 0.0F;
}

std::optional<UiRect> UiTree::rect(UiNodeId id) const {
    return impl_->pixelsOf(id);
}

bool UiTree::visible(UiNodeId id) const {
    return impl_->visible(id);
}

} // namespace kagami::render_2d
