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

void Trial::buildBar(UiNodeId root) {
    Kit kit(tree_);
    const auto bar = kit.add(root, {.id = "bar", .style = barStyle(4)});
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
    const auto full = kit.row(bar, "full");
    kit.icon(full, "full-icon", icons::kExpand, theme::kText);
}

void Trial::buildOutliner(UiNodeId root) {
    Kit kit(tree_);
    const auto panel = kit.add(
        root, {.id = "outliner", .paint = {.fill = theme::kPanel}, .transition = theme::kFade});
    const auto search = kit.add(panel, {.id = "search", .style = {.padding = 8}});
    const auto filter = kit.add(
        search,
        {.kind = UiKind::TextField,
         .id = "filter",
         .style = {.padding = 5, .paddingX = 23},
         .height = 28,
         .textStyle = {theme::kPrimary, theme::kFont},
         .paint = {.fill = theme::kField, .border = 0U, .accent = theme::kAccent, .radius = 3.0F},
         .placeholder = say("Find by name", "按名称查找")});
    kit.add(filter, {.id = "filter-icon",
                     .style = {.absolute = UiRect{4, 4, 20, 20}},
                     .textStyle = {theme::kSecondary},
                     .icon = icons::kSearch});
    const auto rows = kit.add(panel, {.kind = UiKind::Scroll,
                                      .id = "rows",
                                      .style = {.grow = 1},
                                      .paint = {.thumb = 0x5A5A5AFFU}});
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

void Trial::buildInspector(UiNodeId root) {
    Kit kit(tree_);
    const auto panel = kit.add(
        root, {.id = "inspector", .paint = {.fill = theme::kPanel}, .transition = theme::kFade});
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
                                      .paint = {.thumb = 0x5A5A5AFFU}});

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

void Trial::buildExposure(UiNodeId root) {
    Kit kit(tree_);
    const auto strip = kit.add(root, {.id = "exposure-strip", .style = barStyle(10)});
    kit.text(strip, "exposure-label", say("Exposure", "曝光"), theme::kSecondary);
    kit.add(strip, {.kind = UiKind::Slider,
                    .id = "exposure",
                    .style = {.grow = 1},
                    .width = 1,
                    .height = 14,
                    .paint = {.fill = 0x4A4A4AFFU, .accent = theme::kAccent},
                    .value = 0.5F,
                    .transition = theme::kFade});
    kit.text(strip, "ev", "+0.00 EV", theme::kSelectedText, 62);
    kit.icon(kit.row(strip, "reset"), "reset-icon", icons::kRevert, theme::kText);
}

void Trial::buildMenus(UiNodeId root) {
    Kit kit(tree_);
    const auto menu = [&](std::string id) {
        return kit.add(root, {.id = std::move(id),
                              .style = {.padding = 5},
                              .paint = {.fill = theme::kSection,
                                        .border = theme::kEdge,
                                        .radius = 7.0F,
                                        .borderWidth = 1.0F},
                              .shadow = theme::kFloating,
                              .transition = theme::kFade,
                              .shown = false});
    };
    const auto item = [&](UiNodeId parent, const std::string& id, std::string title,
                          ui::UiIcon icon, std::string key = "") {
        const auto row = kit.row(parent, id, 26);
        kit.icon(row, id + "-icon", icon, theme::kAccent);
        kit.text(row, id + "-title", std::move(title));
        if (!key.empty()) {
            kit.spacer(row, id + "-space");
            kit.text(row, id + "-key", std::move(key), theme::kSecondary);
        }
    };
    const auto view = menu("view-menu");
    item(view, "toggle-full", say("Full view", "全景视图"), {}, "F4");
    item(view, "toggle-outliner", say("Outliner", "大纲"), icons::kCheck);
    item(view, "toggle", say("Inspector", "检查器"), icons::kCheck);
    const auto object = menu("object-menu");
    item(object, "revert", say("Revert object", "还原此对象"), icons::kRevert);
    item(object, "revert-all", say("Revert all", "全部还原"), {});
}

void Trial::placeWork(float width, float height) {
    const float left = outliner_[0] ? std::min(kOutlinerWidth, width * 0.3F) : 0.0F;
    const float right = inspector_ ? std::min(kInspectorWidth, width * 0.35F) : 0.0F;
    tree_.setStyle(tree_.find("bar"), placed(barStyle(4), {0, 0, width, kBar}));
    tree_.setStyle(tree_.find("outliner"), placed({}, {0, kBar, left, height - kBar}));
    tree_.setStyle(tree_.find("inspector"),
                   placed({}, {width - right, kBar, right, height - kBar}));
    tree_.setStyle(
        tree_.find("exposure-strip"),
        placed(barStyle(10), {left, height - kExposure, width - left - right, kExposure}));
}

void Trial::placeFull(float width, float height) {
    const float bottom = height - kFloatMargin;
    const float strip = std::min(420.0F, width - (2.0F * kFloatMargin));
    tree_.setStyle(
        tree_.find("exposure-strip"),
        placed(barStyle(10), {(width - strip) / 2.0F, bottom - kFloatHeight, strip, kFloatHeight}));
    tree_.setStyle(tree_.find("outliner"),
                   placed({}, {kFloatMargin, (2.0F * kFloatMargin) + kFloatHeight, kOutlinerWidth,
                               bottom - (2.0F * kFloatMargin) - kFloatHeight}));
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
        tree_.setStyle(tree_.find("inspector"),
                       placed({}, {width - kFloatMargin - kInspectorWidth, (height - tall) / 2.0F,
                                   kInspectorWidth, tall}));
        tree_.layout(viewport_);
    };
    fit(width, height);
    tree_.setScroll(tree_.find("inspector-body"), 0);
    tree_.layout(viewport_);
    float content = kFloatHeight;
    if (inspector_) { // It starts at the margin now.
        for (const Section& section : sections_) {
            content = std::max(content, end(section.id + "-section", true) - kFloatMargin);
        }
    }
    // The room at the end keeps the lowest section off the round corners.
    fit(end("full", false) - kFloatMargin + 8.0F, content + 6.0F);
}

void Trial::place() {
    const auto paint = [&](std::string_view id, std::uint32_t fill) {
        const auto node = tree_.find(id);
        tree_.setPaint(node, {.fill = fill, .radius = full_ ? kFloatRadius : 0.0F});
        tree_.setShadow(node, full_ ? theme::kFloating : ui::UiShadow{});
    };
    paint("bar", theme::kHeader);
    paint("outliner", theme::kPanel);
    paint("inspector", theme::kPanel);
    paint("exposure-strip", theme::kHeader);
    for (const std::string_view id : {"bar-space", "mode"}) {
        tree_.setShown(tree_.find(id), !full_);
    }
    tree_.setShown(tree_.find("outliner"), outliner_[full_ ? 1 : 0]);
    tree_.setShown(tree_.find("inspector"), inspector_);
    tree_.setIcon(tree_.find("toggle-full-icon"), full_ ? icons::kCheck : ui::UiIcon{});
    tree_.setIcon(tree_.find("toggle-outliner-icon"),
                  outliner_[full_ ? 1 : 0] ? icons::kCheck : ui::UiIcon{});
    tree_.setIcon(tree_.find("toggle-icon"), inspector_ ? icons::kCheck : ui::UiIcon{});
    const auto width = static_cast<float>(viewport_.width / viewport_.scale);
    const auto height = static_cast<float>(viewport_.height / viewport_.scale);
    if (full_) {
        placeFull(width, height);
    } else {
        placeWork(width, height);
        tree_.layout(viewport_);
    }
    if (menu_.empty()) {
        return;
    }
    if (const auto anchor = tree_.rect(tree_.find(menu_))) {
        const auto scale = static_cast<float>(viewport_.scale);
        const float rows = menu_ == "view" ? 3.0F : 2.0F;
        tree_.setStyle(tree_.find(menu_ + "-menu"),
                       placed({.padding = 5},
                              {anchor->x / scale, ((anchor->y + anchor->height) / scale) + 6.0F,
                               190, (rows * 26.0F) + 10.0F}));
        tree_.layout(viewport_);
    }
}

} // namespace kagami::editor
