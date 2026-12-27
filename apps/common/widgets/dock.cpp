// SPDX-License-Identifier: Apache-2.0
// The nodes of docked panels; dock_drag.cpp has what the pointer does with them. All of them are
// children of one node, so that a panel can go anywhere without losing its content.
#include "dock.hpp"

#include "icons.hpp"
#include "kit.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <format>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiDirection;
using ui::UiKind;
using ui::UiNodeId;
using ui::UiRect;

namespace {

constexpr float kGrip = 6.0F;
constexpr float kCorner = 14.0F;
constexpr float kTabInset = 8.0F;
constexpr float kTabGap = 4.0F;

UiRect inset(UiRect rect, float by) {
    return {rect.x + by, rect.y + by, std::max(0.0F, rect.width - (2.0F * by)),
            std::max(0.0F, rect.height - (2.0F * by))};
}

} // namespace

Dock::Dock(ui::UiTree& tree, UiNodeId parent, std::string id, std::vector<DockPanel> panels,
           DockLayout layout)
    : tree_(&tree), id_(std::move(id)), panels_(std::move(panels)) {
    Kit kit(tree);
    // Without the ring of a drop target: the preview says more.
    host_ = kit.add(parent, {.id = id_, .paint = {.accent = 0U}, .accepts = id_});
    center_ = kit.add(host_, {.id = id_ + "-center"});
    for (const DockPanel& panel : panels_) {
        bodies_.push_back(
            kit.add(host_, {.kind = UiKind::Scroll, .id = idOf("body", panel.id), .shown = false}));
    }
    preview_ = kit.add(host_, {.id = id_ + "-preview",
                               .paint = {.fill = (theme::kAccent & 0xFFFFFF00U) | 0x14U,
                                         .border = theme::kAccent,
                                         .radius = theme::kRadius,
                                         .borderWidth = 1.0F},
                               .shown = false});
    setLayout(std::move(layout));
}

std::string Dock::idOf(std::string_view part, std::string_view panel) const {
    return std::format("{}-{}-{}", id_, part, panel);
}

const std::string& Dock::titleOf(std::string_view panel) const {
    return std::ranges::find(panels_, panel, &DockPanel::id)->title;
}

UiNodeId Dock::body(std::string_view panel) const {
    const auto found = std::ranges::find(panels_, panel, &DockPanel::id);
    KAGAMI_ASSERT(found != panels_.end(), "the dock does not have this panel");
    return bodies_[static_cast<std::size_t>(found - panels_.begin())];
}

bool Dock::overCenter() const {
    const UiNodeId hovered = tree_->hovered();
    return hovered == center_ || hovered == host_;
}

void Dock::setLayout(DockLayout layout) {
    KAGAMI_ASSERT(
        std::ranges::all_of(
            panels_, [&](const auto& panel) { return layout.groupOf(panel.id).has_value(); }),
        "the layout must have every panel");
    layout_ = std::move(layout);
    arrange();
    dirty_ = true;
}

void Dock::setOpen(std::string_view panel, bool open) {
    layout_.setOpen(panel, open);
    dirty_ = true;
}

void Dock::setDocked(bool docked) {
    dirty_ = dirty_ || docked_ != docked;
    docked_ = docked;
}

void Dock::addFrame(Frame& frame) const {
    Kit kit(*tree_);
    const std::string& first = frame.panels.front();
    frame.node = kit.add(host_, {.id = idOf("frame", first)});
    frame.header =
        kit.add(frame.node, {.kind = frame.floating ? UiKind::Button : UiKind::Box,
                             .id = idOf("header", first),
                             .style = {.direction = UiDirection::Row},
                             .height = kHeader,
                             .paint = {.accent = theme::kAccent},
                             .drag = frame.floating ? ui::UiDrag::Move : ui::UiDrag::None});
    for (const std::string& panel : frame.panels) {
        const std::string name = idOf("tab", panel);
        const auto tab = kit.add(frame.header, {.kind = UiKind::Button,
                                                .id = name,
                                                .style = {.paddingX = kTabInset,
                                                          .gap = kTabGap,
                                                          .direction = UiDirection::Row,
                                                          .crossAlign = ui::UiAlign::Center},
                                                .height = kHeader,
                                                .carries = id_});
        kit.text(tab, name + "-title", titleOf(panel));
        kit.add(tab, {.kind = UiKind::Button,
                      .id = idOf("close", panel),
                      .width = ui::kUiIconGrid,
                      .height = ui::kUiIconGrid,
                      .textStyle = {theme::kSecondary},
                      .paint = {.fill = 0U,
                                .accent = theme::kAccent,
                                .radius = theme::kRadius,
                                .hover = theme::kButtonRaised},
                      .icon = icons::kClose,
                      .iconSize = 12.0F});
    }
    if (!frame.floating) {
        return;
    }
    const auto grip = [&](std::string_view part, ui::UiDrag drag) {
        return kit.add(host_, {.kind = UiKind::Button,
                               .id = idOf(part, first),
                               .paint = {.fill = 0U, .accent = theme::kAccent, .hover = 0U},
                               .drag = drag});
    };
    frame.grips = {grip("right", ui::UiDrag::Horizontal), grip("bottom", ui::UiDrag::Vertical),
                   grip("corner", ui::UiDrag::Corner)};
}

void Dock::syncFrames(const DockLayout::Places& places) {
    std::vector<Frame> wanted;
    for (const auto& place : places.groups) {
        Frame& frame = wanted.emplace_back(Frame{.floating = place.floating, .group = place.node});
        for (const auto& tab : layout_.group(place.node).tabs) {
            if (tab.open) {
                frame.panels.push_back(tab.panel);
            }
        }
    }
    const auto same = [](const Frame& a, const Frame& b) {
        return a.floating == b.floating && a.panels == b.panels;
    };
    // The ids of the old ones must be free before new ones come.
    for (const Frame& frame : frames_) {
        const auto kept =
            std::ranges::find_if(wanted, [&](const Frame& other) { return same(frame, other); });
        if (kept != wanted.end()) {
            kept->node = frame.node;
            kept->header = frame.header;
            kept->grips = frame.grips;
            continue;
        }
        tree_->remove(frame.node);
        for (const UiNodeId grip : frame.grips) {
            tree_->remove(grip);
        }
    }
    for (Frame& frame : wanted) {
        if (!frame.node.isValid()) {
            addFrame(frame);
        }
    }
    frames_ = std::move(wanted);
}

void Dock::syncBars(const DockLayout::Places& places) {
    const auto kept = [&](std::size_t i) {
        return i < places.dividers.size() &&
               places.dividers[i].direction == bars_[i].divider.direction;
    };
    for (std::size_t i = 0; i < bars_.size(); ++i) {
        if (!kept(i)) {
            tree_->remove(bars_[i].node);
            bars_[i].node = {};
        }
    }
    bars_.resize(places.dividers.size());
    for (std::size_t i = 0; i < bars_.size(); ++i) {
        const auto& divider = places.dividers[i];
        if (!bars_[i].node.isValid()) {
            bars_[i].node = Kit(*tree_).add(host_, {.kind = UiKind::Button,
                                                    .id = std::format("{}-divider-{}", id_, i),
                                                    .paint = {.fill = theme::kWindow,
                                                              .accent = theme::kAccent,
                                                              .radius = 0.0F,
                                                              .hover = theme::kThumb},
                                                    .transition = theme::kFade,
                                                    .drag = divider.direction == UiDirection::Row
                                                                ? ui::UiDrag::Horizontal
                                                                : ui::UiDrag::Vertical});
        }
        bars_[i].divider = divider;
        tree_->setStyle(bars_[i].node, {.absolute = divider.rect});
    }
}

void Dock::placeFrame(const Frame& frame, const DockLayout::PlacedGroup& place) const {
    const float radius = frame.floating ? theme::kFloatingRadius : 0.0F;
    const float edge = frame.floating ? 1.0F : 0.0F;
    const auto count = static_cast<float>(frame.panels.size());
    tree_->setStyle(frame.node, {.padding = edge, .absolute = place.rect});
    tree_->setPaint(frame.node, {.fill = theme::kPanel,
                                 .border = frame.floating ? theme::kEdge : 0U,
                                 .radius = radius,
                                 .borderWidth = edge});
    tree_->setShadow(frame.node, frame.floating ? theme::kFloating : ui::UiShadow{});
    tree_->setPaint(frame.header, {.fill = theme::kHeader,
                                   .accent = theme::kAccent,
                                   .radius = radius,
                                   .hover = theme::kHeader});
    const auto& group = layout_.group(place.node);
    const std::string& active = group.tabs[group.active].panel;
    const float most = (place.rect.width - (2.0F * edge)) / count;
    const float title = most - (2.0F * kTabInset) - kTabGap - ui::kUiIconGrid;
    for (const std::string& panel : frame.panels) {
        const bool front = panel == active;
        const auto tab = tree_->find(idOf("tab", panel));
        const auto text = tree_->find(idOf("tab", panel) + "-title");
        tree_->setPaint(tab, {.fill = front ? theme::kPanel : 0U,
                              .accent = theme::kAccent,
                              .radius = radius,
                              .hover = front ? theme::kPanel : theme::kRaised});
        tree_->setTextColor(text, front ? theme::kPrimary : theme::kSecondary);
        tree_->setStyle(text, {.maxWidth = std::max(1.0F, title)});
        const auto content = body(panel);
        UiRect rect = inset(place.rect, edge);
        rect.y += kHeader;
        rect.height = std::max(0.0F, rect.height - kHeader);
        tree_->setShown(content, front);
        tree_->setStyle(content, {.absolute = rect});
        tree_->setPaint(content, {.fill = theme::kPanel, .radius = radius, .thumb = theme::kThumb});
        tree_->setShadow(content, {});
    }
    if (frame.floating) {
        const UiRect& at = place.rect;
        const float right = at.x + at.width;
        const float bottom = at.y + at.height;
        tree_->setStyle(frame.grips[0],
                        {.absolute = {{right - (kGrip / 2.0F), at.y, kGrip, at.height}}});
        tree_->setStyle(frame.grips[1],
                        {.absolute = {{at.x, bottom - (kGrip / 2.0F), at.width, kGrip}}});
        tree_->setStyle(frame.grips[2],
                        {.absolute = {{right - (kCorner / 2.0F), bottom - (kCorner / 2.0F), kCorner,
                                       kCorner}}});
    }
}

void Dock::order() const {
    std::vector nodes{center_};
    std::vector<UiNodeId> above;
    std::vector<UiNodeId> hidden = bodies_;
    for (const Frame& frame : frames_) {
        std::vector<UiNodeId>& to = frame.floating ? above : nodes;
        to.push_back(frame.node);
        for (const std::string& panel : frame.panels) {
            to.push_back(body(panel));
            std::erase(hidden, to.back());
        }
        if (frame.floating) {
            to.insert(to.end(), frame.grips.begin(), frame.grips.end());
        }
    }
    for (const Bar& bar : bars_) {
        nodes.push_back(bar.node);
    }
    nodes.insert(nodes.end(), above.begin(), above.end());
    nodes.insert(nodes.end(), hidden.begin(), hidden.end());
    nodes.push_back(preview_);
    const bool ordered = tree_->setOrder(host_, nodes);
    KAGAMI_ASSERT(ordered, "the dock lost one of its nodes");
}

void Dock::arrange() {
    const auto places = docked_ ? layout_.place(room()) : DockLayout::Places{.center = room()};
    syncFrames(places);
    syncBars(places);
    for (const DockPanel& panel : panels_) {
        if (docked_ && !layout_.isOpen(panel.id)) {
            tree_->setShown(body(panel.id), false);
        }
    }
    for (std::size_t i = 0; i < frames_.size(); ++i) {
        placeFrame(frames_[i], places.groups[i]);
    }
    tree_->setStyle(host_, {.absolute = area_});
    tree_->setStyle(center_, {.absolute = places.center});
    order();
    places_ = places;
}

bool Dock::update(UiRect area) {
    if (area != area_) {
        area_ = area;
        dirty_ = true;
    }
    const bool moved = std::exchange(dirty_, false);
    if (moved) {
        arrange();
    }
    return showPreview() || moved;
}

} // namespace kagami::widgets
