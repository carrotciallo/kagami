// SPDX-License-Identifier: Apache-2.0
#include "gallery.hpp"

#include "icons.hpp"
#include "kit.hpp"

#include <array>
#include <format>
#include <string_view>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiAlign;
using ui::UiDirection;
using ui::UiNodeId;

namespace {
std::vector<MenuItem> sampleCommands() {
    return {{.id = "outliner",
             .title = "Outliner 大纲",
             .icon = icons::kPanelLeft,
             .key = keyText(platform::KeyCode::Digit1, {.control = true})},
            {.id = "inspector", .title = "Inspector 检查器", .icon = icons::kPanelRight},
            {.id = "camera",
             .title = "Scene camera",
             .icon = icons::kCamera,
             .key = keyText(platform::KeyCode::F4, {.control = true, .shift = true, .alt = true}),
             .separated = true,
             .also = "view"},
            {.id = "revert", .title = "Revert (disabled)", .icon = icons::kRevert}};
}
} // namespace

Gallery::Gallery(ui::UiTree& tree, UiNodeId parent, Hints& hints, Toasts& toasts)
    : tree_(&tree), toasts_(&toasts),
      page_(Kit(tree).add(parent, {.kind = ui::UiKind::Scroll,
                                   .id = "gallery-page",
                                   .style = {.padding = 16, .gap = 10, .grow = 1},
                                   .paint = {.thumb = theme::kThumb}})),
      menu_(
          tree, "gallery-menu",
          {{.id = "gallery-cut", .title = "Cut", .key = "Ctrl+X"},
           {.id = "gallery-copy", .title = "Copy", .key = "Ctrl+C"},
           {.id = "gallery-paste", .title = "Paste (disabled)", .key = "Ctrl+V"},
           {.id = "gallery-add", .title = "Add", .separated = true},
           {.id = "gallery-model",
            .title = "Model",
            .icon = icons::kModel,
            .within = "gallery-add"},
           {.id = "gallery-light", .title = "Light", .icon = icons::kSun, .within = "gallery-add"},
           {.id = "gallery-spot", .title = "Spot", .within = "gallery-light"},
           {.id = "gallery-rect", .title = "Rect", .within = "gallery-light"},
           {.id = "gallery-snap", .title = "Snap to grid", .separated = true}}),
      dialog_(tree, "gallery-dialog", "Close without saving?",
              "The scene has 3 changes that are not in a file yet. 关闭后这些修改会丢失。",
              {{.id = "gallery-keep", .title = "Cancel"},
               {.id = "gallery-lose", .title = "Discard", .look = ButtonLook::Danger},
               {.id = "gallery-save", .title = "Save", .look = ButtonLook::Primary}}),
      palette_(tree, "gallery-palette", sampleCommands(), "Find a command 查找命令",
               "No such command") {
    palette_.setChecked("outliner", true);
    palette_.setChecked("inspector", false);
    palette_.setEnabled("revert", false);
    menu_.setEnabled("gallery-paste", false);
    menu_.setChecked("gallery-snap", true);
    addButtons(hints);
    addChoices();
    addFields();
    addFloating();
}

UiNodeId Gallery::addRow(const std::string& id, std::string title) {
    Kit kit(*tree_);
    const auto row = kit.add(page_, {.id = id + "-row",
                                     .style = {.gap = 10,
                                               .minHeight = theme::kMenuRow,
                                               .direction = UiDirection::Row,
                                               .crossAlign = UiAlign::Center}});
    kit.text(row, id + "-label", std::move(title), theme::kSecondary, 90);
    return row;
}

void Gallery::addButtons(Hints& hints) {
    Kit kit(*tree_);
    const auto buttons = addRow("gallery-buttons", "Button 按钮");
    kit.button(buttons, "gallery-normal", "Normal");
    kit.button(buttons, "gallery-primary", "Primary", ButtonLook::Primary);
    kit.button(buttons, "gallery-danger", "Delete", ButtonLook::Danger);
    kit.button(buttons, "gallery-quiet", "Quiet", ButtonLook::Quiet);
    kit.button(buttons, "gallery-icon", "Revert", ButtonLook::Normal, icons::kRevert);
    tree_->setEnabled(kit.button(buttons, "gallery-off", "Disabled"), false);
    const auto small = addRow("gallery-tools", "Icon button");
    hints.add(kit.iconButton(small, "gallery-revert", icons::kRevert), "Revert the selection",
              "Ctrl+R");
    hints.add(kit.iconButton(small, "gallery-expand", icons::kExpand), "Fill the window 铺满窗口");
    const auto search = kit.iconButton(small, "gallery-find", icons::kSearch);
    hints.add(search, "Find (disabled)");
    tree_->setEnabled(search, false);
    tools_ = std::make_unique<ToolBar>(*tree_, small, "gallery-bar", hints, sampleCommands());
    tools_->setChecked("outliner", true);
    tools_->setEnabled("revert", false);
}

void Gallery::addChoices() {
    Kit kit(*tree_);
    const auto checks = addRow("gallery-checks", "Check, switch");
    checks_.emplace_back(*tree_, checks, "gallery-check-on", "Shadows", true);
    checks_.emplace_back(*tree_, checks, "gallery-check-off", "阴影", false);
    checks_.emplace_back(*tree_, checks, "gallery-check-dim", "Disabled", true);
    tree_->setEnabled(tree_->find("gallery-check-dim"), false);
    kit.toggle(checks, "gallery-toggle-on", true);
    kit.toggle(checks, "gallery-toggle-off", false);
    tree_->setEnabled(kit.toggle(checks, "gallery-toggle-dim", true), false);
    const std::vector<Choice::Option> tools{
        {.title = "Move"}, {.title = "Rotate"}, {.title = "Scale"}};
    const auto segments = addRow("gallery-segments", "Segments");
    choices_.emplace_back(*tree_, segments, "gallery-tool", Choice::Look::Segments, tools, 0);
    choices_.emplace_back(*tree_, segments, "gallery-tool-dim", Choice::Look::Segments, tools, 1);
    tree_->setEnabled(tree_->find("gallery-tool-dim"), false);
    const auto tabs = addRow("gallery-tabs", "Tabs");
    choices_.emplace_back(*tree_, tabs, "gallery-tab", Choice::Look::Tabs,
                          std::vector<Choice::Option>{{.title = "Scene", .icon = icons::kEntity},
                                                      {.title = "资产", .icon = icons::kModel},
                                                      {.title = "History"}},
                          0);
}

void Gallery::addFields() {
    Kit kit(*tree_);
    const auto cell = [&](UiNodeId row, const std::string& id) {
        return kit.add(row, {.id = id + "-cell", .width = 150});
    };
    const auto text = addRow("gallery-text", "Text");
    kit.field(cell(text, "gallery-name"), "gallery-name", "Spot 灯", "Name");
    kit.field(cell(text, "gallery-hint"), "gallery-hint", "", "Placeholder");
    kit.setInvalid(kit.field(cell(text, "gallery-bad"), "gallery-bad", "not a path"), true);
    tree_->setEnabled(kit.field(cell(text, "gallery-dim"), "gallery-dim", "Disabled"), false);
    const auto numbers = addRow("gallery-numbers", "Number");
    for (const auto& [axis, color] :
         std::array{std::pair{"X", theme::kAxisX}, std::pair{"Y", theme::kAxisY},
                    std::pair{"Z", theme::kAxisZ}}) {
        numbers_.emplace_back(*tree_, cell(numbers, std::format("gallery-number-{}", axis)),
                              NumberField::Desc{.id = std::format("gallery-{}", axis),
                                                .label = axis,
                                                .labelColor = color});
    }
    const auto dim = cell(numbers, "gallery-number-dim");
    numbers_.emplace_back(*tree_, dim, NumberField::Desc{.id = "gallery-w", .label = "W"});
    tree_->setEnabled(dim, false);
    const auto pick = addRow("gallery-pick", "Select, search");
    const std::vector<std::string> levels{"Low", "Medium", "High", "Ultra 极高"};
    selects_.emplace_back(*tree_, cell(pick, "gallery-level"), "gallery-level", levels, 2);
    selects_.emplace_back(*tree_, cell(pick, "gallery-level-dim"), "gallery-level-dim", levels, 0);
    tree_->setEnabled(tree_->find("gallery-level-dim"), false);
    searches_.emplace_back(*tree_, cell(pick, "gallery-search"), "gallery-search", "Find 查找");
    const auto sliders = addRow("gallery-sliders", "Slider");
    for (const bool enabled : {true, false}) {
        const std::string id = enabled ? "gallery-slider" : "gallery-slider-dim";
        tree_->setEnabled(kit.slider(cell(sliders, id), id, 0.4F), enabled);
    }
}

void Gallery::addFloating() {
    Kit kit(*tree_);
    const auto row = addRow("gallery-floating", "Floating");
    kit.button(row, "gallery-open-menu", "Menu", ButtonLook::Normal, icons::kOpen);
    kit.button(row, "gallery-open-dialog", "Dialog");
    kit.button(row, "gallery-open-palette", "Commands");
    kit.button(row, "gallery-toast-good", "Saved");
    kit.button(row, "gallery-toast-bad", "Failed");
    const auto lists = addRow("gallery-lists", "Scroll bar");
    const auto list = kit.add(
        lists, {.kind = ui::UiKind::Scroll,
                .id = "gallery-list",
                .style = {.padding = 4},
                .width = 310,
                .height = 100,
                .paint = {.fill = theme::kField, .radius = theme::kRadius, .thumb = theme::kThumb},
                .contextMenu = true});
    for (int i = 1; i <= 12; ++i) {
        const std::string id = std::format("gallery-item-{}", i);
        kit.text(kit.row(list, id), id + "-title", std::format("Right click for a menu {}", i));
    }
}

void Gallery::handle(const ui::UiEvent& event) {
    const auto pass = [&](auto& components) {
        for (auto& component : components) {
            (void)component.handle(event); // Nothing depends on the values.
        }
    };
    pass(checks_);
    pass(choices_);
    pass(selects_);
    pass(numbers_);
    pass(searches_);
    if (const auto item = menu_.handle(event)) {
        toasts_->show(std::format("Chosen: {}", *item), Toasts::Tone::Info);
    }
    auto command = palette_.handle(event);
    command = command ? command : tools_->handle(event);
    if (command) {
        toasts_->show(std::format("Command: {}", *command), Toasts::Tone::Info);
    }
    if (const auto answer = dialog_.handle(event)) {
        toasts_->show(std::format("Answered: {}", *answer), Toasts::Tone::Info);
    }
    if (event.kind == ui::UiEventKind::ContextMenu && event.id == "gallery-list") {
        menu_.openAtPointer();
    }
    if (event.kind != ui::UiEventKind::Activate) {
        return;
    }
    if (event.id == "gallery-open-menu") {
        menu_.openBelow(tree_->find(event.id));
    } else if (event.id == "gallery-open-dialog") {
        dialog_.open();
    } else if (event.id == "gallery-open-palette") {
        constexpr float kWidth = 800.0F; // Of the page in the pictures.
        palette_.open(kWidth);
    } else if (event.id == "gallery-toast-good") {
        toasts_->show("Saved garden.scene.json 已保存", Toasts::Tone::Good);
    } else if (event.id == "gallery-toast-bad") {
        toasts_->show("The file cannot be written: the disk is full", Toasts::Tone::Danger);
    }
}

bool Gallery::update(float seconds) {
    return menu_.update(seconds);
}

} // namespace kagami::widgets
