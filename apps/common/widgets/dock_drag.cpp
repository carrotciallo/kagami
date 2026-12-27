// SPDX-License-Identifier: Apache-2.0
// What the pointer does with docked panels: tabs, dividers and floating frames.
#include "dock.hpp"
#include "theme.hpp"

#include <algorithm>
#include <array>
#include <ranges>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiDirection;
using ui::UiEventKind;
using ui::UiNodeId;
using ui::UiPoint;
using ui::UiRect;

namespace {

constexpr float kEdgeReach = 20.0F; ///< Of the sides of the whole dock.
constexpr float kSideReach = 0.25F; ///< Of the sides of a group, as a share of it.
constexpr UiRect kLeastFloat{.width = 160, .height = 100};

bool contains(const UiRect& rect, UiPoint at) {
    return at.x >= rect.x && at.x < rect.x + rect.width && at.y >= rect.y &&
           at.y < rect.y + rect.height;
}

struct SideReach {
    DockSide side{};
    float distance = 0.0F;
};

/// The side of `rect` that `at` is nearest to, and how far away it is as a share of the rect.
SideReach nearest(const UiRect& rect, UiPoint at) {
    const float x = (at.x - rect.x) / rect.width;
    const float y = (at.y - rect.y) / rect.height;
    return std::ranges::min(
        std::array{SideReach{DockSide::Left, x}, SideReach{DockSide::Right, 1.0F - x},
                   SideReach{DockSide::Top, y}, SideReach{DockSide::Bottom, 1.0F - y}},
        {}, &SideReach::distance);
}

/// A strip of `size` at one side of `rect`.
UiRect stripOf(const UiRect& rect, DockSide side, float size) {
    switch (side) {
    case DockSide::Left:
        return {rect.x, rect.y, size, rect.height};
    case DockSide::Right:
        return {rect.x + rect.width - size, rect.y, size, rect.height};
    case DockSide::Top:
        return {rect.x, rect.y, rect.width, size};
    case DockSide::Bottom:
        return {rect.x, rect.y + rect.height - size, rect.width, size};
    }
    std::unreachable();
}

float across(const UiRect& rect, DockSide side) {
    return side == DockSide::Left || side == DockSide::Right ? rect.width : rect.height;
}

} // namespace

bool Dock::handle(const ui::UiEvent& event) {
    const UiNodeId node = tree_->find(event.id);
    if (event.kind == UiEventKind::FocusChanged) {
        if (std::get<bool>(event.value)) {
            raiseAround(node);
        }
        return false;
    }
    if (event.kind == UiEventKind::Drop && node == host_) {
        const auto to = aim();
        if (to && !carried_.empty()) {
            layout_.settle(room());
            layout_.dock(carried_, to->target);
            arrange(); // The next event may be for a frame, whose group has another number now.
            dirty_ = true;
        }
        return true;
    }
    return handleTab(event) || handleBar(event, node) || handleFrame(event, node);
}

bool Dock::handleTab(const ui::UiEvent& event) {
    const auto panelOf = [&](std::string_view part) {
        return std::ranges::find_if(
            panels_, [&](const DockPanel& panel) { return event.id == idOf(part, panel.id); });
    };
    if (const auto closed = panelOf("close"); closed != panels_.end()) {
        if (event.kind == UiEventKind::Activate) {
            setOpen(closed->id, false);
        }
        return true;
    }
    const auto tab = panelOf("tab");
    if (tab == panels_.end()) {
        return false;
    }
    if (event.kind == UiEventKind::Activate) {
        setOpen(tab->id, true);
    } else if (event.kind == UiEventKind::CarryStart) {
        carried_ = tab->id;
    } else if (event.kind == UiEventKind::DragEnd) {
        carried_.clear();
    }
    return true;
}

bool Dock::handleBar(const ui::UiEvent& event, UiNodeId node) {
    const auto bar = std::ranges::find(bars_, node, &Bar::node);
    if (!node.isValid() || bar == bars_.end()) {
        return false;
    }
    if (event.kind == UiEventKind::Drag) {
        if (!drag_) {
            layout_.settle(room());
            drag_ = Drag{};
        }
        // What a neighbor at its least size does not take, the pointer has to go back first.
        drag_->moved.x += std::get<float>(event.value);
        drag_->moved.x -= layout_.moveDivider(bar->divider, drag_->moved.x);
        dirty_ = true;
    } else if (event.kind == UiEventKind::DragEnd) {
        drag_.reset();
    }
    return true;
}

bool Dock::handleFrame(const ui::UiEvent& event, UiNodeId node) {
    const auto frame = std::ranges::find_if(frames_, [&](const Frame& candidate) {
        return candidate.floating &&
               (candidate.header == node || std::ranges::contains(candidate.grips, node));
    });
    if (!node.isValid() || frame == frames_.end()) {
        return false;
    }
    if (event.kind == UiEventKind::Drag) {
        dragFloat(*frame, node, event.value);
    } else if (event.kind == UiEventKind::DragEnd) {
        drag_.reset();
    }
    return true;
}

void Dock::dragFloat(const Frame& frame, UiNodeId node, const ui::UiValue& way) {
    if (!drag_) {
        const auto place =
            std::ranges::find(places_.groups, frame.group, &DockLayout::PlacedGroup::node);
        drag_ = Drag{.start = place->rect};
    }
    if (const auto* both = std::get_if<UiPoint>(&way)) {
        drag_->moved.x += both->x;
        drag_->moved.y += both->y;
    } else {
        (node == frame.grips[0] ? drag_->moved.x : drag_->moved.y) += std::get<float>(way);
    }
    UiRect rect = drag_->start;
    if (node == frame.header) {
        rect.x =
            std::clamp(rect.x + drag_->moved.x, 0.0F, std::max(0.0F, area_.width - rect.width));
        rect.y =
            std::clamp(rect.y + drag_->moved.y, 0.0F, std::max(0.0F, area_.height - rect.height));
    } else {
        const auto grow = [](float length, float by, float least, float room) {
            return std::clamp(length + by, std::min(least, room), room);
        };
        rect.width = grow(rect.width, drag_->moved.x, kLeastFloat.width, area_.width - rect.x);
        rect.height = grow(rect.height, drag_->moved.y, kLeastFloat.height, area_.height - rect.y);
    }
    layout_.setFloat(frame.group, rect);
    dirty_ = true;
}

void Dock::raiseAround(UiNodeId node) {
    while (node.isValid() && tree_->parent(node) != host_) {
        node = tree_->parent(node);
    }
    if (!node.isValid()) {
        return;
    }
    for (const Frame& frame : frames_) {
        const bool holds = frame.node == node || std::ranges::contains(frame.grips, node) ||
                           std::ranges::any_of(frame.panels, [&](const std::string& panel) {
                               return body(panel) == node;
                           });
        if (holds && frame.floating) {
            layout_.raise(frame.group);
            dirty_ = true;
        }
    }
}

UiRect Dock::carriedRect() const {
    const auto from = layout_.groupOf(carried_);
    const auto place = std::ranges::find(
        places_.groups, from, [](const auto& candidate) { return std::optional(candidate.node); });
    return place != places_.groups.end() ? place->rect : UiRect{.width = 280, .height = 220};
}

std::optional<Dock::Aim> Dock::aimBeside(std::size_t node, const UiRect& rect, UiPoint at) const {
    const auto [side, distance] = nearest(rect, at);
    if (distance > kSideReach) {
        return std::nullopt;
    }
    const float whole = across(rect, side);
    const bool center = node == layout_.center();
    const float half = (whole - DockLayout::kGap) / 2.0F;
    const float size = center ? std::min(across(carriedRect(), side), half) : half;
    return Aim{.target = DockBeside{.node = node, .side = side, .size = size},
               .preview = stripOf(rect, side, size)};
}

Dock::Aim Dock::aimInto(const DockLayout::PlacedGroup& place, UiPoint at) const {
    const auto scale = [&](std::string_view panel) { // Its tab, in the coordinates of `at`.
        const auto tab = tree_->pointerIn(tree_->find(idOf("tab", panel)));
        const auto pixels = tree_->rect(tree_->find(idOf("tab", panel)));
        const auto host = tree_->rect(host_);
        const float logical = pixels && host ? pixels->width * area_.width / host->width : 0.0F;
        return UiRect{.x = at.x - (tab.value_or(UiPoint{}).x * logical), .width = logical};
    };
    const auto& tabs = layout_.group(place.node).tabs;
    std::size_t index = 0;
    float line = place.rect.x;
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        if (tabs[i].open) {
            const UiRect tab = scale(tabs[i].panel);
            if (at.x < tab.x + (tab.width / 2.0F)) {
                break;
            }
            line = tab.x + tab.width;
        }
        index = i + 1;
    }
    return {.target = DockInto{.node = place.node, .index = index},
            .preview = {line - 1.0F, place.rect.y, 3.0F, kHeader}};
}

std::optional<Dock::Aim> Dock::aimAtGroup(const DockLayout::PlacedGroup& place, UiPoint at) const {
    if (at.y < place.rect.y + kHeader) {
        return aimInto(place, at);
    }
    if (!place.floating) {
        if (const auto beside = aimBeside(place.node, place.rect, at)) {
            return beside;
        }
    }
    if (layout_.groupOf(carried_) == place.node) {
        return std::nullopt; // It is there already.
    }
    return Aim{.target =
                   DockInto{.node = place.node, .index = layout_.group(place.node).tabs.size()},
               .preview = place.rect};
}

std::optional<Dock::Aim> Dock::aim() const {
    const auto share = tree_->pointerIn(host_);
    if (carried_.empty() || !share) {
        return std::nullopt;
    }
    const UiPoint at{.x = share->x * area_.width, .y = share->y * area_.height};
    const auto own = layout_.groupOf(carried_);
    const bool alone = own && layout_.group(*own).openTabs() == 1;
    const auto under = [&](bool floating) {
        const auto found = std::ranges::find_if(
            places_.groups.rbegin(), places_.groups.rend(), [&](const auto& place) {
                // A panel that is alone in its frame takes the frame with it.
                return place.floating == floating && contains(place.rect, at) &&
                       !(floating && alone && place.node == own);
            });
        return found == places_.groups.rend() ? nullptr : &*found;
    };
    if (const auto* place = under(true)) {
        return aimAtGroup(*place, at);
    }
    const auto edge = nearest(room(), at);
    const float whole = across(room(), edge.side);
    if (edge.distance * whole < kEdgeReach) {
        const float size = std::min(across(carriedRect(), edge.side), whole / 2.0F);
        return Aim{.target = DockEdge{.side = edge.side, .size = size},
                   .preview = stripOf(room(), edge.side, size)};
    }
    if (const auto* place = under(false)) {
        return alone && place->node == own ? std::nullopt : aimAtGroup(*place, at);
    }
    if (!contains(places_.center, at)) {
        return std::nullopt;
    }
    if (const auto beside = aimBeside(layout_.center(), places_.center, at)) {
        return beside;
    }
    UiRect rect = carriedRect();
    rect.width = std::clamp(rect.width, kLeastFloat.width, 420.0F);
    rect.height = std::clamp(rect.height, kLeastFloat.height, 360.0F);
    rect.x = std::clamp(at.x - 40.0F, 0.0F, std::max(0.0F, area_.width - rect.width));
    rect.y = std::clamp(at.y - (kHeader / 2.0F), 0.0F, std::max(0.0F, area_.height - rect.height));
    return Aim{.target = DockFloat{.rect = rect}, .preview = rect};
}

bool Dock::showPreview() {
    const auto to = aim();
    const auto rect = to ? std::optional(to->preview) : std::nullopt;
    if (rect == shownPreview_) {
        return false;
    }
    shownPreview_ = rect;
    tree_->setShown(preview_, rect.has_value());
    tree_->setStyle(preview_, {.absolute = rect.value_or(UiRect{})});
    return true;
}

} // namespace kagami::widgets
