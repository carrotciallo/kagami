// SPDX-License-Identifier: Apache-2.0
// The nodes of the panels and where they stand; shell.cpp has what they do.
#include "shell.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <utility>

namespace kagami::editor {
namespace ui = render_2d;
using ui::UiAlign;
using ui::UiDirection;
using ui::UiKind;
using ui::UiNodeId;
using ui::UiRect;

namespace {
constexpr float kBar = 36.0F;
constexpr float kOutlinerWidth = 240.0F;
constexpr float kInspectorWidth = 336.0F;
constexpr float kExposure = 32.0F;
constexpr float kFloatMargin = 16.0F; ///< Of the full view.
constexpr float kFloatHeight = 44.0F;
constexpr float kFloatRadius = 12.0F;

ui::UiStyle barStyle(float gap) {
    return {
        .paddingX = 12, .gap = gap, .direction = UiDirection::Row, .crossAlign = UiAlign::Center};
}

ui::UiStyle placed(ui::UiStyle style, UiRect rect) {
    style.absolute = rect;
    return style;
}
} // namespace

std::vector<widgets::DockPanel> Shell::panels() const {
    return {{.id = "outliner", .title = say("Outliner", "大纲")},
            {.id = "inspector", .title = say("Inspector", "检查器")}};
}

widgets::DockLayout Shell::defaultLayout() {
    widgets::DockLayout layout;
    layout.dock("outliner",
                widgets::DockEdge{.side = widgets::DockSide::Left, .size = kOutlinerWidth});
    layout.dock("inspector",
                widgets::DockEdge{.side = widgets::DockSide::Right, .size = kInspectorWidth});
    return layout;
}

void Shell::buildStage() {
    const auto gallery = Kit(tree_).add(view_, {.id = "gallery", .transition = theme::kFade});
    const auto page = [&](std::string id) {
        return Kit(tree_).add(gallery, {.id = std::move(id), .style = {.grow = 1}});
    };
    gallery_ =
        std::make_unique<widgets::Gallery>(tree_, page("gallery-components"), hints_, toasts_);
    data_ = std::make_unique<widgets::DataGallery>(tree_, page("gallery-data"), toasts_);
    docking_ = std::make_unique<widgets::DockGallery>(tree_, page("gallery-docking"), toasts_);
}

void Shell::buildBar(std::string_view scene) {
    Kit kit(tree_);
    const auto bar = kit.add(root_, {.id = "bar", .style = barStyle(4)});
    kit.add(bar, {.kind = UiKind::Text,
                  .id = "brand",
                  .style = {.paddingX = 4},
                  .text = std::string(scene),
                  .textStyle = {theme::kPrimary, 13},
                  .maxLines = 1});
    // Always there, so that the menus stay in their places.
    kit.add(bar, {.id = "modified", .width = 6, .height = 6});
    for (const auto& [id, title] : std::array{
             std::pair{"file", say("File", "文件")}, std::pair{"edit", say("Edit", "编辑")},
             std::pair{"create", say("Create", "新建")}, std::pair{"view", say("View", "视图")}}) {
        kit.text(kit.row(bar, id), std::format("{}-title", id), title);
    }
    kit.add(bar, {.id = "tools-space", .width = 8, .height = 1});
    toolBar_ =
        std::make_unique<widgets::ToolBar>(tree_, bar, "tool", hints_, commands(Place::ToolBar));
    kit.spacer(bar, "bar-space");
    kit.text(bar, "mode", "", theme::kSecondary);
    hints_.add(kit.iconButton(bar, "full", icons::kExpand), say("Full view", "全景视图"), "F4");
}

void Shell::buildExposure() {
    Kit kit(tree_);
    const auto strip = kit.add(stage_, {.id = "exposure-strip", .style = barStyle(10)});
    kit.text(strip, "exposure-label", say("Exposure", "曝光"), theme::kSecondary);
    kit.slider(strip, "exposure", 0.5F);
    kit.number(strip, "ev", "+0.00 EV", theme::kSelectedText, 62);
    hints_.add(kit.iconButton(strip, "reset", icons::kRevert),
               say("Reset the exposure", "重置曝光"));
}

UiRect Shell::dockArea() const {
    const auto width = static_cast<float>(viewport_.width / viewport_.scale);
    const auto height = static_cast<float>(viewport_.height / viewport_.scale);
    return full_ ? UiRect{0, 0, width, height}
                 : UiRect{0, kBar, width, std::max(0.0F, height - kBar)};
}

void Shell::placeWork() {
    const auto width = static_cast<float>(viewport_.width / viewport_.scale);
    tree_.setStyle(tree_.find("bar"), placed(barStyle(4), {0, 0, width, kBar}));
    tree_.setStyle(tree_.find("gallery"), {.grow = 1});
    ui::UiStyle strip = barStyle(10);
    strip.minHeight = kExposure;
    tree_.setStyle(tree_.find("exposure-strip"), strip);
    tree_.layout(viewport_);
}

void Shell::placeFull(float width, float height) {
    const float bottom = height - kFloatMargin;
    const float strip = std::min(420.0F, width - (2.0F * kFloatMargin));
    tree_.setStyle(
        tree_.find("exposure-strip"),
        placed(barStyle(10), {(width - strip) / 2.0F, bottom - kFloatHeight, strip, kFloatHeight}));
    tree_.setStyle(dock_.body("outliner"),
                   placed({}, {kFloatMargin, (2.0F * kFloatMargin) + kFloatHeight, kOutlinerWidth,
                               bottom - (2.0F * kFloatMargin) - kFloatHeight}));
    const float side = kInspectorWidth + (2.0F * kFloatMargin);
    const float top = (2.0F * kFloatMargin) + kFloatHeight;
    tree_.setStyle(tree_.find("gallery"), placed({}, {side, top, width - (2.0F * side),
                                                      bottom - kFloatMargin - kFloatHeight - top}));
    // The bar and the inspector are as large as what they hold, which only a layout knows.
    const auto scale = static_cast<float>(viewport_.scale);
    const auto endOf = [&](std::string_view id) {
        const auto rect = tree_.rect(tree_.find(id));
        return rect ? (rect->x + rect->width) / scale : 0.0F;
    };
    const auto fit = [&](float barWidth, float inspectorHeight) {
        const float tall = std::min(inspectorHeight, height - (2.0F * kFloatMargin));
        tree_.setStyle(tree_.find("bar"),
                       placed(barStyle(4), {kFloatMargin, kFloatMargin, barWidth, kFloatHeight}));
        tree_.setStyle(dock_.body("inspector"),
                       placed({}, {width - kFloatMargin - kInspectorWidth, (height - tall) / 2.0F,
                                   kInspectorWidth, tall}));
        tree_.layout(viewport_);
    };
    fit(width, height);
    float content = kFloatHeight;
    if (const auto list = tree_.rect(tree_.find("field")); list && fullInspector_) {
        // Its panel starts at the margin now.
        content = std::max(content, ((list->y + grid_->height()) / scale) - kFloatMargin);
    }
    // The room at the end keeps the lowest section off the round corners.
    fit(endOf("full") - kFloatMargin + 8.0F, content + 6.0F);
}

void Shell::place() {
    const auto paint = [&](UiNodeId node, std::uint32_t fill) {
        tree_.setPaint(node, {.fill = fill, .radius = full_ ? kFloatRadius : 0.0F});
        tree_.setShadow(node, full_ ? theme::kFloating : ui::UiShadow{});
    };
    paint(tree_.find("bar"), theme::kHeader);
    paint(tree_.find("gallery"), theme::kPanel);
    paint(tree_.find("exposure-strip"), theme::kHeader);
    if (full_) { // Else the dock does it.
        for (const std::string_view panel : {"outliner", "inspector"}) {
            paint(dock_.body(panel), theme::kPanel);
            tree_.setShown(dock_.body(panel), panelShown(panel));
        }
    }
    for (const std::string_view id : {"bar-space", "mode"}) {
        tree_.setShown(tree_.find(id), !full_);
    }
    tree_.setShown(tree_.find("gallery"), page_ != Page::None);
    tree_.setShown(tree_.find("gallery-components"), page_ == Page::Components);
    tree_.setShown(tree_.find("gallery-data"), page_ == Page::Data);
    tree_.setShown(tree_.find("gallery-docking"), page_ == Page::Docking);
    if (full_) {
        placeFull(static_cast<float>(viewport_.width / viewport_.scale),
                  static_cast<float>(viewport_.height / viewport_.scale));
    } else {
        placeWork();
    }
}
} // namespace kagami::editor
