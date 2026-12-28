// SPDX-License-Identifier: Apache-2.0
// What the user can do: one table for the menus, the tool bar, the palette and the shortcuts.
#include "shell.hpp"

#include <algorithm>
#include <span>
#include <utility>

namespace kagami::editor {
namespace {

using platform::KeyCode;
namespace ui = render_2d;

struct Command {
    std::string_view id;
    std::string_view english;
    std::string_view chinese;
    ui::UiIcon icon;
    KeyCode key = KeyCode::Unknown;
    ui::UiModifiers held;
    bool object = false; ///< In the menu of objects, and not in that of the view.
    bool tool = false;   ///< Also in the tool bar.
    bool separated = false;
};

/// In the order of the menus. The icons are ready only once the program runs.
std::span<const Command> table() {
    constexpr ui::UiModifiers kControl{.control = true};
    static const std::vector<Command> kCommands{
        {.id = "toggle-full", .english = "Full view", .chinese = "全景视图", .key = KeyCode::F4},
        {.id = "toggle-outliner",
         .english = "Outliner",
         .chinese = "大纲",
         .icon = icons::kPanelLeft,
         .key = KeyCode::Digit1,
         .held = kControl,
         .tool = true},
        {.id = "toggle",
         .english = "Inspector",
         .chinese = "检查器",
         .icon = icons::kPanelRight,
         .key = KeyCode::Digit2,
         .held = kControl,
         .tool = true},
        {.id = "reset-panels", .english = "Reset the panels", .chinese = "重置面板"},
        {.id = "scene-camera",
         .english = "Scene camera",
         .chinese = "回到场景相机",
         .icon = icons::kCamera,
         .key = KeyCode::R,
         .tool = true,
         .separated = true},
        {.id = "reset-exposure", .english = "Reset the exposure", .chinese = "重置曝光"},
        {.id = "toggle-gallery",
         .english = "Component gallery",
         .chinese = "组件展示",
         .separated = true},
        {.id = "toggle-data", .english = "Data components", .chinese = "数据组件"},
        {.id = "toggle-docking", .english = "Docking", .chinese = "停靠面板"},
        {.id = "find",
         .english = "Find by name",
         .chinese = "按名称查找",
         .key = KeyCode::F,
         .held = kControl,
         .object = true},
        {.id = "revert",
         .english = "Revert object",
         .chinese = "还原此对象",
         .icon = icons::kRevert,
         .object = true,
         .tool = true,
         .separated = true},
        {.id = "revert-all", .english = "Revert all", .chinese = "全部还原", .object = true},
        {.id = "commands",
         .english = "All commands",
         .chinese = "所有命令",
         .icon = icons::kSearch,
         .key = KeyCode::P,
         .held = {.control = true, .shift = true},
         .tool = true,
         .separated = true}};
    return kCommands;
}

} // namespace

std::vector<widgets::MenuItem> Shell::commands(Place place) const {
    std::vector<widgets::MenuItem> items;
    for (const Command& command : table()) {
        const auto shows = [&] {
            switch (place) {
            case Place::ViewMenu:
                return !command.object;
            case Place::ObjectMenu:
                return command.object;
            case Place::ToolBar:
                return command.tool;
            case Place::Palette:
                return command.id != "commands"; // It is open already.
            }
            std::unreachable();
        };
        if (!shows()) {
            continue;
        }
        items.push_back({.id = std::string(command.id),
                         .title = say(command.english, command.chinese),
                         .icon = command.icon,
                         .key = command.key == KeyCode::Unknown
                                    ? ""
                                    : widgets::keyText(command.key, command.held),
                         .separated = command.separated,
                         .also = say(command.chinese, command.english)});
    }
    return items;
}

void Shell::addShortcuts() {
    for (const Command& command : table()) {
        if (command.key != KeyCode::Unknown) {
            tree_.addShortcut(command.key, command.held, std::string(command.id));
        }
    }
}

void Shell::showCommands() {
    for (const auto& [id, on] :
         {std::pair{"toggle-full", full_}, std::pair{"toggle-outliner", panelShown("outliner")},
          std::pair{"toggle", panelShown("inspector")},
          std::pair{"toggle-gallery", page_ == Page::Components},
          std::pair{"toggle-data", page_ == Page::Data},
          std::pair{"toggle-docking", page_ == Page::Docking}}) {
        viewMenu_.setChecked(id, on);
        palette_.setChecked(id, on);
        toolBar_->setChecked(id, on);
    }
    const bool edited = std::ranges::contains(originals_, current_.entity, &Edit::entity);
    for (const auto& [id, useful] :
         {std::pair{"reset-panels", !full_}, std::pair{"reset-exposure", offset_ != 0.0F},
          std::pair{"revert", edited}, std::pair{"revert-all", !originals_.empty()}}) {
        viewMenu_.setEnabled(id, useful);
        palette_.setEnabled(id, useful);
        toolBar_->setEnabled(id, useful);
    }
}

void Shell::togglePage(Page page) {
    page_ = page_ == page ? Page::None : page;
    moved_ = true;
}

bool Shell::panelShown(std::string_view panel) const {
    if (!full_) {
        return dock_.layout().isOpen(panel);
    }
    return panel == "outliner" ? fullOutliner_ : fullInspector_;
}

void Shell::togglePanel(std::string_view panel) {
    if (full_) {
        bool& shown = panel == "outliner" ? fullOutliner_ : fullInspector_;
        shown = !shown;
    } else {
        dock_.setOpen(panel, !panelShown(panel));
    }
    moved_ = true;
}

void Shell::revert(bool all) {
    std::erase_if(originals_, [&](const Edit& original) {
        const bool chosen = all || original.entity == current_.entity;
        if (chosen) {
            queue(original);
        }
        return chosen;
    });
    reload();
}

bool Shell::command(std::string_view id) {
    if (id == "full" || id == "toggle-full") {
        full_ = !full_;
        moved_ = true;
    } else if (id == "toggle-outliner") {
        togglePanel("outliner");
    } else if (id == "toggle") {
        togglePanel("inspector");
    } else if (id == "reset-panels") {
        dock_.setLayout(defaultLayout());
        moved_ = true;
    } else if (id == "scene-camera") {
        cameraReset_ = true;
    } else if (id == "reset" || id == "reset-exposure") {
        setExposure(0);
        tree_.setValue(tree_.find("exposure"), 0.5F);
    } else if (id == "toggle-gallery") {
        togglePage(Page::Components);
    } else if (id == "toggle-data") {
        togglePage(Page::Data);
    } else if (id == "toggle-docking") {
        togglePage(Page::Docking);
    } else if (id == "find") {
        if (!panelShown("outliner")) {
            togglePanel("outliner");
        }
        findNext_ = true;
        moved_ = true;
    } else if (id == "revert") {
        revert(false);
    } else if (id == "revert-all") {
        revert(true);
    } else if (id == "commands") {
        palette_.open(static_cast<float>(viewport_.width / viewport_.scale));
    } else {
        return false;
    }
    return true;
}

} // namespace kagami::editor
