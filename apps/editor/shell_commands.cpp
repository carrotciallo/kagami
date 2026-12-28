// SPDX-License-Identifier: Apache-2.0
// What the user can do: one table for the menus, the tool bar, the palette and the shortcuts.
#include "shell.hpp"

#include <algorithm>
#include <map>
#include <optional>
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
    enum class Menu : std::uint8_t { File, Edit, Create, View } menu = Menu::View;
    bool context = false; ///< Also in the menu of an entity.
    bool tool = false;    ///< Also in the tool bar.
    bool separated = false;
};

/// In the order of the menus. The icons are ready only once the program runs.
std::span<const Command> table() {
    constexpr ui::UiModifiers kControl{.control = true};
    static const std::vector<Command> kCommands{
        {.id = "save",
         .english = "Save",
         .chinese = "保存",
         .icon = icons::kSave,
         .key = KeyCode::S,
         .held = kControl,
         .menu = Command::Menu::File,
         .tool = true},
        {.id = "quit",
         .english = "Quit",
         .chinese = "退出",
         .key = KeyCode::Q,
         .held = kControl,
         .menu = Command::Menu::File,
         .separated = true},
        {.id = "undo",
         .english = "Undo",
         .chinese = "撤销",
         .icon = icons::kRevert,
         .key = KeyCode::Z,
         .held = kControl,
         .menu = Command::Menu::Edit,
         .tool = true},
        {.id = "redo",
         .english = "Redo",
         .chinese = "重做",
         .icon = icons::kRedo,
         .key = KeyCode::Z,
         .held = {.control = true, .shift = true},
         .menu = Command::Menu::Edit,
         .tool = true},
        {.id = "toggle-full", .english = "Full view", .chinese = "全景视图", .key = KeyCode::F4},
        {.id = "toggle-outliner",
         .english = "Outliner",
         .chinese = "大纲",
         .icon = icons::kPanelLeft,
         .key = KeyCode::Digit1,
         .held = kControl,
         .tool = true,
         .separated = true},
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
        {.id = "place-camera",
         .english = "Move the scene camera here",
         .chinese = "场景相机移到此处"},
        {.id = "reset-exposure", .english = "Reset the exposure", .chinese = "重置曝光"},
        {.id = "toggle-gallery",
         .english = "Component gallery",
         .chinese = "组件展示",
         .separated = true},
        {.id = "toggle-data", .english = "Data components", .chinese = "数据组件"},
        {.id = "toggle-docking", .english = "Docking", .chinese = "停靠面板"},
        {.id = "cut",
         .english = "Cut",
         .chinese = "剪切",
         .key = KeyCode::X,
         .held = kControl,
         .menu = Command::Menu::Edit,
         .context = true,
         .separated = true},
        {.id = "copy",
         .english = "Copy",
         .chinese = "复制",
         .key = KeyCode::C,
         .held = kControl,
         .menu = Command::Menu::Edit,
         .context = true},
        {.id = "paste",
         .english = "Paste",
         .chinese = "粘贴",
         .key = KeyCode::V,
         .held = kControl,
         .menu = Command::Menu::Edit,
         .context = true},
        {.id = "duplicate",
         .english = "Duplicate",
         .chinese = "创建副本",
         .key = KeyCode::D,
         .held = kControl,
         .menu = Command::Menu::Edit,
         .context = true},
        {.id = "rename",
         .english = "Rename",
         .chinese = "重命名",
         .key = KeyCode::F2,
         .menu = Command::Menu::Edit,
         .context = true},
        {.id = "add-component",
         .english = "Add a component",
         .chinese = "添加组件",
         .icon = icons::kAdd,
         .menu = Command::Menu::Edit,
         .context = true},
        {.id = "delete",
         .english = "Delete",
         .chinese = "删除",
         .key = KeyCode::Delete,
         .menu = Command::Menu::Edit,
         .context = true},
        {.id = "create-empty",
         .english = "Empty entity",
         .chinese = "空实体",
         .menu = Command::Menu::Create},
        {.id = "create-spot",
         .english = "Spot light",
         .chinese = "聚光灯",
         .menu = Command::Menu::Create,
         .separated = true},
        {.id = "create-rect",
         .english = "Rect light",
         .chinese = "矩形灯",
         .menu = Command::Menu::Create},
        {.id = "create-sun", .english = "Sun", .chinese = "太阳", .menu = Command::Menu::Create},
        {.id = "find",
         .english = "Find by name",
         .chinese = "按名称查找",
         .key = KeyCode::F,
         .held = kControl,
         .menu = Command::Menu::Edit,
         .separated = true},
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
            case Place::FileMenu:
                return command.menu == Command::Menu::File;
            case Place::EditMenu:
                return command.menu == Command::Menu::Edit;
            case Place::CreateMenu:
                return command.menu == Command::Menu::Create;
            case Place::ContextMenu:
                return command.context;
            case Place::ViewMenu:
                return command.menu == Command::Menu::View;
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
        items.push_back(
            {.id = (place == Place::ContextMenu ? "context-" : "") + std::string(command.id),
             .title = say(command.english, command.chinese),
             .icon = command.icon,
             .key =
                 command.key == KeyCode::Unknown ? "" : widgets::keyText(command.key, command.held),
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
    // The other key that people know.
    tree_.addShortcut(KeyCode::Y, {.control = true}, "redo");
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
    const bool any = !selection_.empty();
    for (const auto& [id, useful] :
         {std::pair{"reset-panels", !full_}, std::pair{"reset-exposure", offset_ != 0.0F},
          std::pair{"save", document_.modified}, std::pair{"undo", document_.canUndo},
          std::pair{"redo", document_.canRedo}, std::pair{"cut", any}, std::pair{"copy", any},
          std::pair{"duplicate", any}, std::pair{"delete", any}, std::pair{"rename", any},
          std::pair{"add-component", any}}) {
        contextMenu_.setEnabled(std::string("context-") + id, useful);
        fileMenu_.setEnabled(id, useful);
        editMenu_.setEnabled(id, useful);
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

std::optional<Action> Shell::actionOf(std::string_view id) const {
    using Kind = EntityAction::Kind;
    const std::map<std::string_view, Action> actions{
        {"save", Save{}},
        {"quit", Quit{}},
        {"undo", Undo{}},
        {"redo", Redo{}},
        {"cut", EntityAction{.kind = Kind::Cut, .entities = selection_}},
        {"copy", EntityAction{.kind = Kind::Copy, .entities = selection_}},
        {"paste", Paste{}},
        {"place-camera", PlaceCamera{}},
        {"duplicate", EntityAction{.kind = Kind::Duplicate, .entities = selection_}},
        {"delete", EntityAction{.kind = Kind::Remove, .entities = selection_}},
        {"create-empty", Create{NewEntity::Empty}},
        {"create-spot", Create{NewEntity::Spot}},
        {"create-rect", Create{NewEntity::Rect}},
        {"create-sun", Create{NewEntity::Sun}}};
    const auto found = actions.find(id);
    return found == actions.end() ? std::nullopt : std::optional(found->second);
}

bool Shell::command(std::string_view id) {
    if (auto action = actionOf(id)) {
        actions_.push_back(std::move(*action));
    } else if (id == "full" || id == "toggle-full") {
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
    } else if (id == "rename") {
        if (!panelShown("inspector")) {
            togglePanel("inspector");
        }
        renameNext_ = true;
        revealNext_ = "Name";
        moved_ = true;
    } else if (id == "add" || id == "add-component") {
        openComponents();
    } else if (id == "commands") {
        palette_.open(static_cast<float>(viewport_.width / viewport_.scale));
    } else {
        return false;
    }
    return true;
}

} // namespace kagami::editor
