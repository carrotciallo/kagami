// SPDX-License-Identifier: Apache-2.0
// The nodes of the panels and where they stand; trial.cpp has what they do.
#include "trial.hpp"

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
constexpr float kInspectorWidth = 304.0F;
constexpr float kExposure = 32.0F;
constexpr float kLabelWidth = 62.0F;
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

std::vector<widgets::DockPanel> Trial::panels() const {
    return {{.id = "outliner", .title = say("Outliner", "大纲")},
            {.id = "inspector", .title = say("Inspector", "检查器")}};
}

widgets::DockLayout Trial::defaultLayout() {
    widgets::DockLayout layout;
    layout.dock("outliner",
                widgets::DockEdge{.side = widgets::DockSide::Left, .size = kOutlinerWidth});
    layout.dock("inspector",
                widgets::DockEdge{.side = widgets::DockSide::Right, .size = kInspectorWidth});
    return layout;
}

void Trial::buildStage() {
    const auto gallery = Kit(tree_).add(stage_, {.id = "gallery", .transition = theme::kFade});
    const auto page = [&](std::string id) {
        return Kit(tree_).add(gallery, {.id = std::move(id), .style = {.grow = 1}});
    };
    gallery_ =
        std::make_unique<widgets::Gallery>(tree_, page("gallery-components"), hints_, toasts_);
    data_ = std::make_unique<widgets::DataGallery>(tree_, page("gallery-data"), toasts_);
    docking_ = std::make_unique<widgets::DockGallery>(tree_, page("gallery-docking"), toasts_);
}

void Trial::buildBar() {
    Kit kit(tree_);
    const auto bar = kit.add(root_, {.id = "bar", .style = barStyle(4)});
    kit.add(bar, {.kind = UiKind::Text,
                  .id = "brand",
                  .style = {.paddingX = 4},
                  .text = "Mirror-0",
                  .textStyle = {theme::kPrimary, 13},
                  .maxLines = 1});
    for (const auto& [id, title] : std::array{std::pair{"view", say("View", "视图")},
                                              std::pair{"object", say("Object", "对象")}}) {
        kit.text(kit.row(bar, id), std::format("{}-title", id), title);
    }
    kit.spacer(bar, "bar-space");
    kit.text(bar, "mode",
             std::format("{}   {}", say("Paused", "已暂停"),
                         language_ == Language::Chinese
                             ? std::format("{} 个实体", scene_->size())
                             : std::format("{} entities", scene_->size())),
             theme::kSecondary);
    hints_.add(kit.iconButton(bar, "full", icons::kExpand), say("Full view", "全景视图"), "F4");
}

void Trial::buildOutliner() {
    Kit kit(tree_);
    const auto panel = kit.add(dock_.body("outliner"), {.id = "outliner", .style = {.grow = 1}});
    const auto search = kit.add(panel, {.id = "search", .style = {.padding = 8}});
    filter_ = std::make_unique<widgets::SearchField>(tree_, search, "filter",
                                                     say("Find by name", "按名称查找"));
    const auto rows = kit.add(panel, {.kind = UiKind::Scroll,
                                      .id = "rows",
                                      .style = {.grow = 1},
                                      .paint = {.thumb = theme::kThumb}});
    groups_ = {{.id = "group-model"}, {.id = "group-light"}, {.id = "group-other"}};
    for (const auto entity : scene_->entities()) {
        std::size_t group = scene_->get<runtime::Model>(entity) != nullptr ? 0 : 2;
        if (scene_->get<runtime::Light>(entity) != nullptr) {
            group = 1;
        }
        groups_[group].entities.push_back(entity);
    }
    const std::array titles{say("Models", "模型"), say("Lights", "光照"), say("Other", "其他")};
    for (std::size_t i = 0; i < groups_.size(); ++i) {
        const Group& group = groups_[i];
        const auto header = kit.row(rows, group.id);
        kit.icon(header, group.id + "-icon", icons::kOpen);
        kit.text(header, group.id + "-title", titles[i], theme::kPrimary);
        kit.spacer(header, group.id + "-space");
        kit.text(header, group.id + "-count", std::format("{}", group.entities.size()),
                 theme::kSecondary);
        for (const auto entity : group.entities) {
            addRow(rows, entity);
        }
    }
    kit.add(rows, {.kind = UiKind::Text,
                   .id = "empty",
                   .style = {.padding = 8, .paddingX = 4},
                   .text = say("Nothing with this name", "没有匹配的名称"),
                   .textStyle = {theme::kSecondary, theme::kFont},
                   .shown = false});
}

UiNodeId Trial::addSection(UiNodeId parent, const std::string& id, std::string title) {
    Kit kit(tree_);
    const auto section = kit.add(parent, {.id = id + "-section"});
    const auto header = kit.add(section, {.kind = UiKind::Button,
                                          .id = id,
                                          .style = {.paddingX = 8,
                                                    .gap = 6,
                                                    .direction = UiDirection::Row,
                                                    .crossAlign = UiAlign::Center},
                                          .height = 26,
                                          .paint = {.fill = theme::kSection,
                                                    .accent = theme::kAccent,
                                                    .radius = 0.0F,
                                                    .hover = theme::kRaised},
                                          .transition = theme::kFade});
    kit.icon(header, id + "-icon", icons::kOpen);
    kit.text(header, id + "-title", std::move(title), theme::kPrimary);
    sections_.push_back({.id = id});
    return kit.add(section, {.id = id + "-body",
                             .style = {.padding = 8, .paddingX = 4, .gap = 5},
                             .transition = theme::kFade});
}

void Trial::addNumbers(UiNodeId parent, const std::string& id, std::string label,
                       std::vector<NumberField::Desc> numbers) {
    Kit kit(tree_);
    const auto row = kit.add(
        parent,
        {.id = id,
         .style = {.gap = 5, .direction = UiDirection::Row, .crossAlign = UiAlign::Center}});
    kit.text(row, id + "-label", std::move(label), theme::kSecondary, kLabelWidth);
    for (auto& number : numbers) {
        fields_.emplace_back(tree_, row, std::move(number));
    }
}

void Trial::buildInspector() {
    Kit kit(tree_);
    const auto panel = kit.add(dock_.body("inspector"), {.id = "inspector", .style = {.grow = 1}});
    const auto head =
        kit.add(panel, {.id = "inspector-head", .style = barStyle(8), .height = kFloatHeight});
    kit.icon(head, "selection-icon", icons::kEntity, theme::kAccent);
    kit.add(head, {.kind = UiKind::Text,
                   .id = "selection",
                   .text = say("No selection", "未选择"),
                   .textStyle = {theme::kPrimary, 14},
                   .maxLines = 1});
    kit.spacer(head, "selection-space");
    kit.text(head, "kind", "", theme::kSecondary);
    const auto body = kit.add(panel, {.kind = UiKind::Scroll,
                                      .id = "inspector-body",
                                      .style = {.grow = 1},
                                      .paint = {.thumb = theme::kThumb}});

    const auto axes = [](std::string_view prefix, double step, int decimals, double least) {
        std::vector<NumberField::Desc> cells;
        for (const auto& [axis, label, color] :
             {std::tuple{"x", "X", theme::kAxisX}, std::tuple{"y", "Y", theme::kAxisY},
              std::tuple{"z", "Z", theme::kAxisZ}}) {
            cells.push_back({.id = std::format("{}{}", prefix, axis),
                             .label = label,
                             .labelColor = color,
                             .step = step,
                             .decimals = decimals,
                             .least = least});
        }
        return cells;
    };
    constexpr double kAny = std::numeric_limits<double>::lowest();
    // The order of the fields is that of Field.
    const auto transform = addSection(body, "transform", say("Transform", "变换"));
    addNumbers(transform, "position", say("Position m", "位置 m"), axes("", 0.01, 3, kAny));
    addNumbers(transform, "rotation", say("Rotation °", "旋转 °"), axes("r", 0.5, 1, kAny));
    addNumbers(transform, "scale", say("Scale", "缩放"), axes("s", 0.01, 3, 0.001));
    const auto light = addSection(body, "light", say("Light", "光源"));
    addNumbers(light, "intensity-row", "", // The unit depends on the kind.
               {{.id = "intensity", .step = 0.005, .decimals = 0, .least = 0, .relative = true}});
    addNumbers(light, "color-row", say("Color", "颜色"),
               {{.id = "red",
                 .label = "R",
                 .labelColor = theme::kAxisX,
                 .decimals = 2,
                 .least = 0,
                 .most = 1},
                {.id = "green",
                 .label = "G",
                 .labelColor = theme::kAxisY,
                 .decimals = 2,
                 .least = 0,
                 .most = 1},
                {.id = "blue",
                 .label = "B",
                 .labelColor = theme::kAxisZ,
                 .decimals = 2,
                 .least = 0,
                 .most = 1}});
    addNumbers(light, "cone-row", say("Cone °", "锥角 °"),
               {{.id = "inner", .step = 0.25, .decimals = 1, .least = 0, .most = 180},
                {.id = "outer", .step = 0.25, .decimals = 1, .least = 0, .most = 180}});
    addNumbers(light, "size-row", say("Size m", "尺寸 m"),
               {{.id = "width", .label = "W", .least = 0.01},
                {.id = "height", .label = "H", .least = 0.01}});
    const auto model = addSection(body, "model", say("Model", "模型"));
    const auto asset = kit.add(
        model, {.id = "asset-row",
                .style = {.gap = 5, .direction = UiDirection::Row, .crossAlign = UiAlign::Center}});
    kit.text(asset, "asset-label", say("Asset", "资产"), theme::kSecondary, kLabelWidth);
    const auto box = kit.add(asset, {.id = "asset-box",
                                     .style = {.paddingX = 6,
                                               .gap = 6,
                                               .grow = 1,
                                               .direction = UiDirection::Row,
                                               .crossAlign = UiAlign::Center},
                                     .width = 1,
                                     .height = theme::kRow,
                                     .paint = {.fill = theme::kField, .radius = 3.0F}});
    kit.icon(box, "asset-icon", icons::kModel);
    kit.add(box, {.kind = UiKind::Text,
                  .id = "asset",
                  .style = {.grow = 1},
                  .width = 1,
                  .textStyle = {theme::kText, theme::kFont},
                  .maxLines = 1});
}

void Trial::buildExposure() {
    Kit kit(tree_);
    const auto strip = kit.add(stage_, {.id = "exposure-strip", .style = barStyle(10)});
    kit.text(strip, "exposure-label", say("Exposure", "曝光"), theme::kSecondary);
    kit.slider(strip, "exposure", 0.5F);
    kit.text(strip, "ev", "+0.00 EV", theme::kSelectedText, 62);
    hints_.add(kit.iconButton(strip, "reset", icons::kRevert),
               say("Reset the exposure", "重置曝光"));
}

std::vector<widgets::MenuItem> Trial::viewItems() const {
    return {
        {.id = "toggle-full", .title = say("Full view", "全景视图"), .key = "F4"},
        {.id = "toggle-outliner", .title = say("Outliner", "大纲")},
        {.id = "toggle", .title = say("Inspector", "检查器")},
        {.id = "reset-panels", .title = say("Reset the panels", "重置面板")},
        {.id = "toggle-gallery", .title = say("Component gallery", "组件展示"), .separated = true},
        {.id = "toggle-data", .title = say("Data components", "数据组件")},
        {.id = "toggle-docking", .title = say("Docking", "停靠面板")}};
}

std::vector<widgets::MenuItem> Trial::objectItems() const {
    return {{.id = "revert", .title = say("Revert object", "还原此对象"), .icon = icons::kRevert},
            {.id = "revert-all", .title = say("Revert all", "全部还原")}};
}

UiRect Trial::dockArea() const {
    const auto width = static_cast<float>(viewport_.width / viewport_.scale);
    const auto height = static_cast<float>(viewport_.height / viewport_.scale);
    return full_ ? UiRect{0, 0, width, height}
                 : UiRect{0, kBar, width, std::max(0.0F, height - kBar)};
}

void Trial::placeWork() {
    const auto width = static_cast<float>(viewport_.width / viewport_.scale);
    tree_.setStyle(tree_.find("bar"), placed(barStyle(4), {0, 0, width, kBar}));
    tree_.setStyle(stage_, {.grow = 1, .mainAlign = UiAlign::End});
    tree_.setStyle(tree_.find("gallery"), {.grow = 1});
    ui::UiStyle strip = barStyle(10);
    strip.minHeight = kExposure;
    tree_.setStyle(tree_.find("exposure-strip"), strip);
    tree_.layout(viewport_);
}

void Trial::placeFull(float width, float height) {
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
    const auto end = [&](std::string_view id, bool down) {
        const auto rect = tree_.rect(tree_.find(id));
        return !rect ? 0.0F : (down ? rect->y + rect->height : rect->x + rect->width) / scale;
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
    tree_.setScroll(tree_.find("inspector-body"), 0);
    tree_.layout(viewport_);
    float content = kFloatHeight;
    if (fullInspector_) { // It starts at the margin now.
        for (const Section& section : sections_) {
            content = std::max(content, end(section.id + "-section", true) - kFloatMargin);
        }
    }
    // The room at the end keeps the lowest section off the round corners.
    fit(end("full", false) - kFloatMargin + 8.0F, content + 6.0F);
}

void Trial::place() {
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
    viewMenu_.setChecked("toggle-full", full_);
    viewMenu_.setChecked("toggle-outliner", panelShown("outliner"));
    viewMenu_.setChecked("toggle", panelShown("inspector"));
    viewMenu_.setChecked("toggle-gallery", page_ == Page::Components);
    viewMenu_.setChecked("toggle-data", page_ == Page::Data);
    viewMenu_.setChecked("toggle-docking", page_ == Page::Docking);
    viewMenu_.setEnabled("reset-panels", !full_);
    if (full_) {
        placeFull(static_cast<float>(viewport_.width / viewport_.scale),
                  static_cast<float>(viewport_.height / viewport_.scale));
    } else {
        placeWork();
    }
}
} // namespace kagami::editor
