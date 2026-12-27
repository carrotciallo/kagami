// SPDX-License-Identifier: Apache-2.0
// Lists whose rows have nodes only while they are in view, and the order of children.
#include "ui_internal.hpp"

#include <algorithm>
#include <ranges>

namespace kagami::render_2d {
namespace {

float rowHeightOf(const UiNodeRecord& list) {
    return std::max(1.0F, list.desc.rowHeight);
}

} // namespace

bool UiTree::setScroll(UiNodeId id, float logicalOffset) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr || (node->desc.kind != UiKind::Scroll && node->desc.kind != UiKind::List)) {
        return false;
    }
    node->scroll = std::max(0.0F, logicalOffset);
    impl_->dirty(id);
    return true;
}

bool UiTree::Impl::sameChildren(const UiNodeRecord& node, std::span<const UiNodeId> ordered) {
    // Both have each node once, or the sets of the same size differ.
    const auto less = [](UiNodeId a, UiNodeId b) { return a.packed() < b.packed(); };
    std::vector<UiNodeId> now = node.children;
    std::vector<UiNodeId> next(ordered.begin(), ordered.end());
    std::ranges::sort(now, less);
    std::ranges::sort(next, less);
    return now == next;
}

bool UiTree::setOrder(UiNodeId id, std::span<const UiNodeId> children) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr || !Impl::sameChildren(*node, children)) {
        return false;
    }
    if (!std::ranges::equal(node->children, children)) {
        node->children.assign(children.begin(), children.end());
        impl_->dirty(id);
    }
    return true;
}

bool UiTree::setRowCount(UiNodeId list, std::size_t count) {
    auto* node = impl_->nodes.get(list);
    if (node == nullptr || node->desc.kind != UiKind::List) {
        return false;
    }
    if (node->rows != count) {
        node->rows = count;
        impl_->dirty(list);
    }
    return true;
}

bool UiTree::setRows(UiNodeId list, std::span<const UiListRow> rows) {
    auto* node = impl_->nodes.get(list);
    if (node == nullptr || !node->rows) {
        return false;
    }
    std::vector<UiNodeId> children;
    children.reserve(rows.size());
    for (const UiListRow& row : rows) {
        children.push_back(row.node);
    }
    if (!Impl::sameChildren(*node, children)) {
        return false;
    }
    for (const UiListRow& row : rows) {
        impl_->nodes.get(row.node)->row = row.row;
    }
    node->children = std::move(children);
    impl_->dirty(list);
    return true;
}

float UiTree::Impl::listScroll(const UiNodeRecord& list) {
    const float content =
        (static_cast<float>(list.rows.value_or(list.children.size())) * rowHeightOf(list)) +
        (list.desc.style.padding * 2.0F);
    return std::clamp(list.scroll, 0.0F, std::max(0.0F, content - list.logical.height));
}

UiRows UiTree::rowsInView(UiNodeId list) const {
    const auto* node = impl_->nodes.get(list);
    if (node == nullptr || node->desc.kind != UiKind::List) {
        return {};
    }
    return visibleUiRows(node->rows.value_or(node->children.size()), rowHeightOf(*node),
                         Impl::listScroll(*node),
                         node->logical.height - (node->desc.style.padding * 2.0F));
}

bool UiTree::revealRow(UiNodeId list, std::size_t row) {
    auto* node = impl_->nodes.get(list);
    if (node == nullptr || node->desc.kind != UiKind::List ||
        row >= node->rows.value_or(node->children.size())) {
        return false;
    }
    const float top = static_cast<float>(row) * rowHeightOf(*node);
    const float room = node->logical.height - (node->desc.style.padding * 2.0F);
    // The top of a row taller than the list wins over its bottom.
    const float next = std::min(std::max(node->scroll, top + rowHeightOf(*node) - room), top);
    if (next != node->scroll) {
        node->scroll = next;
        impl_->dirty(list);
    }
    return true;
}

void UiTree::Impl::placeList(UiNodeRecord& node, UiRect childClip,
                             std::vector<Placement>& pending) const {
    const auto logical = node.logical;
    const float rowHeight = rowHeightOf(node);
    const float inset = node.desc.style.padding;
    const float insetX = uiInsetX(node.desc.style);
    const std::size_t count = node.rows.value_or(node.children.size());
    node.contentHeight = (static_cast<float>(count) * rowHeight) + (inset * 2.0F);
    node.scroll = listScroll(node);
    const auto visible =
        visibleUiRows(count, rowHeight, node.scroll, logical.height - (inset * 2.0F));
    const auto place = [&](UiNodeId child, std::size_t row) {
        if (!nodes.get(child)->desc.shown || row < visible.begin || row >= visible.end) {
            return; // A hidden row stays empty.
        }
        const float rowTop = static_cast<float>(row) * rowHeight;
        const UiRect box{logical.x + insetX, logical.y + inset + rowTop - node.scroll,
                         std::max(0.0F, logical.width - (insetX * 2.0F)), rowHeight};
        node.laidOut.push_back(child);
        pending.push_back(Placement{child, box, childClip});
    };
    if (node.rows) {
        for (const UiNodeId child : node.children) {
            place(child, nodes.get(child)->row);
        }
    } else {
        for (std::size_t i = visible.begin; i < visible.end; ++i) {
            place(node.children[i], i);
        }
    }
}

} // namespace kagami::render_2d
