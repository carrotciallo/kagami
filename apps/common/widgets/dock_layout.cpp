// SPDX-License-Identifier: Apache-2.0
#include "dock_layout.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <ranges>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiDirection;
using ui::UiRect;

namespace {

UiDirection directionOf(DockSide side) {
    return side == DockSide::Left || side == DockSide::Right ? UiDirection::Row
                                                             : UiDirection::Column;
}

bool comesFirst(DockSide side) {
    return side == DockSide::Left || side == DockSide::Top;
}

float lengthOf(const UiRect& rect, UiDirection direction) {
    return direction == UiDirection::Row ? rect.width : rect.height;
}

/// The part of `rect` from `begin` on.
UiRect partOf(const UiRect& rect, UiDirection direction, float begin, float length) {
    return direction == UiDirection::Row ? UiRect{rect.x + begin, rect.y, length, rect.height}
                                         : UiRect{rect.x, rect.y + begin, rect.width, length};
}

/// All of it in `area`, if there is the room.
UiRect clampedTo(UiRect rect, const UiRect& area) {
    rect.width = std::min(rect.width, area.width);
    rect.height = std::min(rect.height, area.height);
    rect.x = std::clamp(rect.x, area.x, area.x + area.width - rect.width);
    rect.y = std::clamp(rect.y, area.y, area.y + area.height - rect.height);
    return rect;
}

} // namespace

struct DockLayout::Measured {
    std::vector<UiRect> rects; ///< By node; empty of those that are not shown.
    Places places;
};

std::size_t DockLayout::Group::openTabs() const {
    return static_cast<std::size_t>(std::ranges::count(tabs, true, &Tab::open));
}

void DockLayout::Group::fixActive() {
    const auto open = [&](std::size_t i) { return tabs[i].open; };
    active = tabs.empty() ? 0 : std::min(active, tabs.size() - 1);
    const auto after = std::views::iota(active, tabs.size());
    const auto before = std::views::iota(std::size_t{0}, active) | std::views::reverse;
    if (const auto next = std::ranges::find_if(after, open); next != after.end()) {
        active = *next;
    } else if (const auto last = std::ranges::find_if(before, open); last != before.end()) {
        active = *last;
    }
}

DockLayout::DockLayout() : nodes_{{.content = Center{}}} {}

std::size_t DockLayout::add(float size, std::variant<Center, Group, Split> content) {
    nodes_.push_back({.size = size, .content = std::move(content)});
    return nodes_.size() - 1;
}

std::size_t DockLayout::center() const {
    const auto found = std::ranges::find_if(
        nodes_, [](const Node& node) { return std::holds_alternative<Center>(node.content); });
    return static_cast<std::size_t>(found - nodes_.begin());
}

const DockLayout::Group& DockLayout::group(std::size_t node) const {
    return std::get<Group>(nodes_[node].content);
}

std::optional<std::size_t> DockLayout::groupOf(std::string_view panel) const {
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        const auto* group = std::get_if<Group>(&nodes_[i].content);
        if (group != nullptr && std::ranges::contains(group->tabs, panel, &Tab::panel)) {
            return i;
        }
    }
    return std::nullopt;
}

bool DockLayout::isOpen(std::string_view panel) const {
    const auto node = groupOf(panel);
    return node && std::ranges::find(group(*node).tabs, panel, &Tab::panel)->open;
}

std::vector<std::size_t> DockLayout::order() const {
    std::vector<std::size_t> out;
    std::vector<std::size_t> pending;
    for (const Float& floating : floats_ | std::views::reverse) {
        pending.push_back(floating.node);
    }
    pending.push_back(root_);
    while (!pending.empty()) {
        const std::size_t node = pending.back();
        pending.pop_back();
        out.push_back(node);
        if (const auto* split = std::get_if<Split>(&nodes_[node].content)) {
            pending.insert(pending.end(), split->children.rbegin(), split->children.rend());
        }
    }
    return out;
}

DockLayout::Traits DockLayout::traits() const {
    Traits out{.shown = std::vector<bool>(nodes_.size()),
               .center = std::vector<bool>(nodes_.size())};
    for (const std::size_t node : order() | std::views::reverse) {
        if (const auto* group = std::get_if<Group>(&nodes_[node].content)) {
            out.shown[node] = group->openTabs() != 0;
        } else if (const auto* split = std::get_if<Split>(&nodes_[node].content)) {
            const auto any = [&](const std::vector<bool>& of) {
                return std::ranges::any_of(split->children, [&](std::size_t i) { return of[i]; });
            };
            out.shown[node] = any(out.shown);
            out.center[node] = any(out.center);
        } else {
            out.shown[node] = true;
            out.center[node] = true;
        }
    }
    return out;
}

void DockLayout::placeSplit(std::size_t node, const Traits& traits, Measured& out) const {
    const auto& split = std::get<Split>(nodes_[node].content);
    const UiRect rect = out.rects[node];
    std::vector<std::size_t> shown;
    float fixed = 0.0F;
    float fills = 0.0F; // How many share the rest.
    const auto fill = [&](std::size_t child) {
        return traits.center[child] || nodes_[child].size <= 0.0F;
    };
    for (const std::size_t child : split.children) {
        if (traits.shown[child]) {
            shown.push_back(child);
            (fill(child) ? fills : fixed) += fill(child) ? 1.0F : nodes_[child].size;
        }
    }
    if (shown.empty()) {
        return;
    }
    const float room = std::max(0.0F, lengthOf(rect, split.direction) -
                                          (kGap * static_cast<float>(shown.size() - 1)));
    // In a small window the others make way for the center; without one they share all of it.
    const float wanted = std::max(0.0F, room - (fills * kLeast));
    const float scale = fixed > 0.0F && (fills == 0.0F || fixed > wanted) ? wanted / fixed : 1.0F;
    const float rest = fills > 0.0F ? (room - (fixed * scale)) / fills : 0.0F;
    float at = 0.0F;
    for (std::size_t i = 0; i < shown.size(); ++i) {
        const std::size_t child = shown[i];
        const float length = fill(child) ? rest : nodes_[child].size * scale;
        out.rects[child] = partOf(rect, split.direction, at, length);
        at += length;
        if (i + 1 < shown.size()) {
            out.places.dividers.push_back({.before = child,
                                           .after = shown[i + 1],
                                           .direction = split.direction,
                                           .rect = partOf(rect, split.direction, at, kGap)});
            at += kGap;
        }
    }
}

DockLayout::Measured DockLayout::measure(UiRect area) const {
    const Traits has = traits();
    Measured out{.rects = std::vector<UiRect>(nodes_.size()), .places = {}};
    out.rects[root_] = area;
    for (const Float& floating : floats_) {
        out.rects[floating.node] = clampedTo(floating.rect, area);
    }
    for (const std::size_t node : order()) {
        if (!has.shown[node]) {
            continue;
        }
        if (std::holds_alternative<Split>(nodes_[node].content)) {
            placeSplit(node, has, out);
        } else if (std::holds_alternative<Center>(nodes_[node].content)) {
            out.places.center = out.rects[node];
        } else {
            out.places.groups.push_back(
                {.node = node,
                 .rect = out.rects[node],
                 .floating = std::ranges::contains(floats_, node, &Float::node)});
        }
    }
    return out;
}

DockLayout::Places DockLayout::place(UiRect area) const {
    return measure(area).places;
}

void DockLayout::settle(UiRect area) {
    const Measured now = measure(area);
    const Traits has = traits();
    for (const std::size_t node : order()) {
        const auto* split = std::get_if<Split>(&nodes_[node].content);
        if (split == nullptr || !has.shown[node]) {
            continue;
        }
        for (const std::size_t child : split->children) {
            if (has.shown[child]) {
                nodes_[child].size = lengthOf(now.rects[child], split->direction);
            }
        }
    }
}

float DockLayout::moveDivider(const Divider& divider, float distance) {
    float& before = nodes_[divider.before].size;
    float& after = nodes_[divider.after].size;
    // What is too small already does not have to grow.
    const float least = std::min(0.0F, kLeast - before);
    const float most = std::max(0.0F, after - kLeast);
    const float moved = std::clamp(distance, least, most);
    before += moved;
    after -= moved;
    return moved;
}

void DockLayout::setFloat(std::size_t node, UiRect rect) {
    std::ranges::find(floats_, node, &Float::node)->rect = rect;
}

void DockLayout::raise(std::size_t node) {
    const auto found = std::ranges::find(floats_, node, &Float::node);
    if (found != floats_.end()) {
        std::rotate(found, std::next(found), floats_.end());
    }
}

void DockLayout::setOpen(std::string_view panel, bool open) {
    const auto node = groupOf(panel);
    KAGAMI_ASSERT(node.has_value(), "the layout does not have this panel");
    auto& group = std::get<Group>(nodes_[*node].content);
    const auto tab = std::ranges::find(group.tabs, panel, &Tab::panel);
    tab->open = open;
    if (open) {
        group.active = static_cast<std::size_t>(tab - group.tabs.begin());
        raise(*node);
    }
    group.fixActive();
}

void DockLayout::insertBeside(std::size_t node, DockSide side, float size, std::size_t added) {
    const UiDirection direction = directionOf(side);
    nodes_[added].size = size;
    for (Node& holder : nodes_) {
        auto* split = std::get_if<Split>(&holder.content);
        const auto child = split != nullptr ? std::ranges::find(split->children, node)
                                            : std::vector<std::size_t>::iterator{};
        if (split == nullptr || child == split->children.end() || split->direction != direction) {
            continue;
        }
        if (nodes_[node].size > 0.0F) { // It gives the room.
            nodes_[node].size = std::max(kLeast, nodes_[node].size - size - kGap);
        }
        split->children.insert(comesFirst(side) ? child : std::next(child), added);
        return;
    }
    // A split takes its place; what stood there takes what the new one leaves.
    const float whole = nodes_[node].size;
    const std::size_t moved = add(0.0F, std::move(nodes_[node].content));
    nodes_[node] = {.size = whole,
                    .content = Split{.direction = direction,
                                     .children = comesFirst(side) ? std::vector{added, moved}
                                                                  : std::vector{moved, added}}};
}

void DockLayout::dock(const std::string& panel, const DockTarget& target) {
    KAGAMI_ASSERT(!panel.empty() && panel.find_first_of(" \n-") != 0 &&
                      panel.find_first_of(" \n") == std::string::npos,
                  "the id of a panel must be one word");
    const auto* into = std::get_if<DockInto>(&target);
    std::size_t index = // In the group that it goes into.
        into != nullptr ? std::min(into->index, group(into->node).tabs.size()) : 0;
    if (const auto from = groupOf(panel)) {
        auto& group = std::get<Group>(nodes_[*from].content);
        const auto tab = std::ranges::find(group.tabs, panel, &Tab::panel);
        const auto position = static_cast<std::size_t>(tab - group.tabs.begin());
        if (into != nullptr && into->node == *from && index > position) {
            --index;
        }
        group.active -= group.active > position ? 1U : 0U;
        group.tabs.erase(tab);
        group.fixActive();
    }
    if (into != nullptr) {
        auto& group = std::get<Group>(nodes_[into->node].content);
        group.tabs.insert(group.tabs.begin() + static_cast<std::ptrdiff_t>(index),
                          {.panel = panel});
        group.active = index;
        raise(into->node);
    } else {
        const std::size_t added = add(0.0F, Group{.tabs = {{.panel = panel}}});
        if (const auto* floating = std::get_if<DockFloat>(&target)) {
            floats_.push_back({.node = added, .rect = floating->rect});
        } else if (const auto* edge = std::get_if<DockEdge>(&target)) {
            insertBeside(root_, edge->side, edge->size, added);
        } else {
            const auto& beside = std::get<DockBeside>(target);
            insertBeside(beside.node, beside.side, beside.size, added);
        }
    }
    tidy();
}

void DockLayout::simplify(std::size_t node) {
    auto& split = std::get<Split>(nodes_[node].content);
    std::vector<std::size_t> children;
    for (const std::size_t child : split.children) {
        const auto& content = nodes_[child].content;
        const auto* inner = std::get_if<Split>(&content);
        const auto* group = std::get_if<Group>(&content);
        if (inner != nullptr && inner->direction == split.direction) {
            children.insert(children.end(), inner->children.begin(), inner->children.end());
        } else if ((inner == nullptr || !inner->children.empty()) &&
                   (group == nullptr || !group->tabs.empty())) {
            children.push_back(child);
        }
    }
    if (children.size() == 1) {
        auto only = std::move(nodes_[children.front()].content);
        nodes_[node].content = std::move(only);
    } else {
        split.children = std::move(children);
    }
}

void DockLayout::tidy() {
    std::erase_if(floats_,
                  [&](const Float& floating) { return group(floating.node).tabs.empty(); });
    for (const std::size_t node : order() | std::views::reverse) {
        if (std::holds_alternative<Split>(nodes_[node].content)) {
            simplify(node);
        }
    }
    const auto used = order();
    std::vector<std::size_t> number(nodes_.size());
    std::vector<Node> nodes;
    for (const std::size_t node : used) {
        number[node] = nodes.size();
        nodes.push_back(std::move(nodes_[node]));
    }
    for (Node& node : nodes) {
        if (auto* split = std::get_if<Split>(&node.content)) {
            std::ranges::transform(split->children, split->children.begin(),
                                   [&](std::size_t child) { return number[child]; });
        }
    }
    for (Float& floating : floats_) {
        floating.node = number[floating.node];
    }
    root_ = number[root_];
    nodes_ = std::move(nodes);
}

} // namespace kagami::widgets
