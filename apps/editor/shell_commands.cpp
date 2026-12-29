// SPDX-License-Identifier: Apache-2.0
// Does what the user chooses in the menus, the tool bar and the palette.
#include "command_table.hpp"
#include "prefab_edits.hpp"
#include "shell.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <span>
#include <utility>

namespace kagami::editor {
namespace {

using platform::KeyCode;

} // namespace

std::vector<widgets::MenuItem> Shell::commands(Place place) const {
    std::vector<widgets::MenuItem> items;
    for (const Command& command : commandTable()) {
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
            case Place::PlayMenu:
                return command.menu == Command::Menu::Play;
            case Place::ViewMenu:
                return command.menu == Command::Menu::View;
            case Place::ToolBar:
                return command.tool;
            case Place::Palette:
                // It is open already, and the titles of menus do nothing.
                return command.id != "commands" &&
                       std::ranges::none_of(commandTable(), [&](const Command& other) {
                           return other.within == command.id;
                       });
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
             .separated = command.separated && place != Place::Palette,
             .within = place == Place::Palette || command.within.empty()
                           ? std::string()
                           : std::string(command.within),
             .also = say(command.chinese, command.english)});
    }
    return items;
}

void Shell::addShortcuts() {
    for (const Command& command : commandTable()) {
        if (command.key != KeyCode::Unknown) {
            tree_.addShortcut(command.key, command.held, std::string(command.id));
        }
    }
    // The other key that people know.
    tree_.addShortcut(KeyCode::Y, {.control = true}, "redo");
}

void Shell::showCommands() {
    using Look = ViewSettings::Look;
    const ViewSettings& view = sceneView_.settings();
    const auto each = [&](const std::string& id, const auto& set) {
        for (widgets::Menu* menu : {&fileMenu_, &editMenu_, &createMenu_, &playMenu_, &viewMenu_}) {
            set(*menu, id);
        }
        set(contextMenu_, "context-" + id);
        set(palette_, id);
        set(*toolBar_, id);
    };
    for (const auto& [id, on] : {std::pair{"toggle-full", full_},
                                 std::pair{"toggle-outliner", panelShown("outliner")},
                                 std::pair{"toggle", panelShown("inspector")},
                                 std::pair{"toggle-assets", panelShown("assets")},
                                 std::pair{"toggle-document", panelShown("document")},
                                 std::pair{"toggle-console", panelShown("console")},
                                 std::pair{"toggle-profiler", panelShown("profiler")},
                                 std::pair{"toggle-agents", panelShown("agents")},
                                 std::pair{"play", play_ == PlayState::Running},
                                 std::pair{"play-program", program_},
                                 std::pair{"toggle-gallery", page_ == Page::Components},
                                 std::pair{"toggle-data", page_ == Page::Data},
                                 std::pair{"toggle-docking", page_ == Page::Docking},
                                 std::pair{"look-lit", view.look == Look::Lit},
                                 std::pair{"look-solid", view.look == Look::Solid},
                                 std::pair{"look-entity", view.look == Look::SolidEntity},
                                 std::pair{"look-false", view.look == Look::FalseColor},
                                 std::pair{"compare", view.compare},
                                 std::pair{"show-grid", view.grid},
                                 std::pair{"show-helpers", view.helpers},
                                 std::pair{"show-colliders", view.colliders},
                                 std::pair{"show-navigation", view.navigation},
                                 std::pair{"tool-move", view.tool == GizmoMode::Move},
                                 std::pair{"tool-rotate", view.tool == GizmoMode::Rotate},
                                 std::pair{"tool-scale", view.tool == GizmoMode::Scale},
                                 std::pair{"tool-local", view.local},
                                 std::pair{"tool-snap", view.snap}}) {
        each(id, [on](auto& where, const std::string& name) { where.setChecked(name, on); });
    }
    const bool any = !selection_.empty();
    const bool edits = document_ != nullptr;
    const auto* instance = selectedInstance();
    const bool project = !project_.title.empty();
    const bool overridden = instance != nullptr && !instance->overridesJson.empty();
    for (const auto& [id, useful] : {std::pair{"reset-panels", !full_},
                                     std::pair{"reset-exposure", offset_ != 0.0F},
                                     std::pair{"new-scene", project},
                                     std::pair{"project-settings", project},
                                     std::pair{"package", project},
                                     std::pair{"open-scene", !project_.scenes.empty()},
                                     std::pair{"place-camera", edits},
                                     std::pair{"create-empty", edits},
                                     std::pair{"create-spot", edits},
                                     std::pair{"create-rect", edits},
                                     std::pair{"create-sun", edits},
                                     std::pair{"paste", edits},
                                     std::pair{"play", edits || play_ != PlayState::None},
                                     std::pair{"play-step", play_ != PlayState::None},
                                     std::pair{"play-stop", play_ != PlayState::None},
                                     std::pair{"take-over", any && play_ != PlayState::None},
                                     std::pair{"play-program", project},
                                     std::pair{"save", state_.modified},
                                     std::pair{"undo", state_.canUndo},
                                     std::pair{"redo", state_.canRedo},
                                     std::pair{"cut", any && edits},
                                     std::pair{"copy", any},
                                     std::pair{"duplicate", any && edits},
                                     std::pair{"delete", any && edits},
                                     std::pair{"rename", any || group_ != 0},
                                     std::pair{"add-component", any},
                                     std::pair{"frame-selection", any},
                                     std::pair{"group", any && edits},
                                     std::pair{"ungroup", group_ != 0},
                                     std::pair{"make-prefab", any && edits},
                                     std::pair{"open-prefab", instance != nullptr},
                                     std::pair{"apply-prefab", overridden},
                                     std::pair{"revert-prefab", overridden}}) {
        each(id,
             [useful](auto& where, const std::string& name) { where.setEnabled(name, useful); });
    }
}

void Shell::togglePage(Page page) {
    page_ = page_ == page ? Page::None : page;
    moved_ = true;
}

bool Shell::panelShown(std::string_view panel) const {
    if (full_) {
        return fullPanels_.contains(panel);
    }
    const auto node = dock_.layout().groupOf(panel);
    if (!node || !dock_.layout().isOpen(panel)) {
        return false;
    }
    const widgets::DockLayout::Group& group = dock_.layout().group(*node);
    return group.tabs[group.active].panel == panel; // Otherwise it is behind another tab.
}

void Shell::togglePanel(std::string_view panel) {
    if (full_) {
        const bool shown = panelShown(panel);
        if (std::ranges::contains(kTrayPanels, panel)) {
            std::erase_if(fullPanels_, [](const std::string& other) {
                return std::ranges::contains(kTrayPanels, other);
            });
        }
        if (shown) {
            fullPanels_.erase(std::string(panel));
        } else {
            fullPanels_.emplace(panel);
        }
    } else {
        dock_.setOpen(panel, !panelShown(panel));
    }
    moved_ = true;
}

std::optional<Action> Shell::actionOf(std::string_view id) const {
    using Kind = EntityAction::Kind;
    const bool document = editsDocument();
    const auto either = [&](Action scene, DocumentAction::Kind kind) {
        return document ? DocumentAction{.kind = kind} : std::move(scene);
    };
    const std::map<std::string_view, Action> actions{
        {"save", Save{.document = document}},
        {"project-settings", AssetAction{.kind = AssetAction::Kind::Game}},
        {"quit", Quit{}},
        {"play", PlayAction{}},
        {"play-step", PlayAction{.kind = PlayAction::Kind::Step}},
        {"play-stop", PlayAction{.kind = PlayAction::Kind::Stop}},
        {"play-program", PlayAction{.kind = PlayAction::Kind::Program}},
        {"take-over", PlayAction{.kind = PlayAction::Kind::TakeOver, .entities = selection_}},
        {"undo", either(Undo{}, DocumentAction::Kind::Undo)},
        {"redo", either(Redo{}, DocumentAction::Kind::Redo)},
        {"cut", EntityAction{.kind = Kind::Cut, .entities = selection_}},
        {"copy", EntityAction{.kind = Kind::Copy, .entities = selection_}},
        {"paste", Paste{}},
        {"place-camera", PlaceCamera{}},
        {"duplicate", EntityAction{.kind = Kind::Duplicate, .entities = selection_}},
        {"delete", EntityAction{.kind = Kind::Remove, .entities = selection_}},
        {"frame-selection", FrameEntities{selection_}},
        {"create-empty", Create{NewEntity::Empty}},
        {"create-spot", Create{NewEntity::Spot}},
        {"create-rect", Create{NewEntity::Rect}},
        {"create-sun", Create{NewEntity::Sun}}};
    const auto found = actions.find(id);
    return found == actions.end() ? std::nullopt : std::optional(found->second);
}

bool Shell::viewCommand(std::string_view id) {
    using Look = ViewSettings::Look;
    ViewSettings& view = sceneView_.settings();
    const std::map<std::string_view, Look> looks{{"look-lit", Look::Lit},
                                                 {"look-solid", Look::Solid},
                                                 {"look-entity", Look::SolidEntity},
                                                 {"look-false", Look::FalseColor}};
    const std::map<std::string_view, GizmoMode> tools{{"tool-move", GizmoMode::Move},
                                                      {"tool-rotate", GizmoMode::Rotate},
                                                      {"tool-scale", GizmoMode::Scale}};
    const std::map<std::string_view, bool*> switches{
        {"tool-local", &view.local},          {"tool-snap", &view.snap},
        {"compare", &view.compare},           {"show-grid", &view.grid},
        {"show-helpers", &view.helpers},      {"show-colliders", &view.colliders},
        {"show-navigation", &view.navigation}};
    if (const auto look = looks.find(id); look != looks.end()) {
        // Asking for the look that is on goes back to the image.
        view.look = view.look == look->second ? Look::Lit : look->second;
    } else if (const auto tool = tools.find(id); tool != tools.end()) {
        view.tool = tool->second;
    } else if (const auto on = switches.find(id); on != switches.end()) {
        *on->second = !*on->second;
    } else {
        return false;
    }
    dirty_ = true;
    return true;
}

void Shell::pickScene() {
    picker_.setItems(project_.scenes);
    picked_ = {.what = Picked::What::Scene};
    picker_.open(static_cast<float>(viewport_.width / viewport_.scale));
}

void Shell::pickProject() {
    std::vector<widgets::MenuItem> items{
        {.id = "other", .title = say("Another directory…", "其他目录…"), .icon = icons::kFolder}};
    for (std::size_t i = 0; i < project_.recent.size(); ++i) {
        const std::u8string path = project_.recent[i].u8string();
        items.push_back({.id = std::to_string(i), .title = {path.begin(), path.end()}});
    }
    picker_.setItems(items);
    picked_ = {.what = Picked::What::Project};
    picker_.open(static_cast<float>(viewport_.width / viewport_.scale));
}

bool Shell::projectCommand(std::string_view id) {
    const std::map<std::string_view, Question> kinds{{"new-empty", Question::EmptyProject},
                                                     {"new-room", Question::RoomProject},
                                                     {"new-diorama", Question::DioramaProject}};
    if (const auto kind = kinds.find(id); kind != kinds.end()) {
        ask(kind->second, say("New project", "新建项目"),
            say("A new directory for it, which gives the project its name:",
                "项目的新目录，目录名就是项目名："),
            "");
    } else if (id == "new-scene") {
        ask(Question::SceneName, say("New scene", "新建场景"), say("Its name:", "名称："), "");
    } else if (id == "open-scene") {
        pickScene();
    } else if (id == "package") {
        ask(Question::PackagePath, say("Package the game", "打包游戏"),
            say("The directory for the packages:", "放置发行包的目录："),
            project_.packages.string());
    } else if (id == "open-project") {
        pickProject();
    } else {
        return false;
    }
    return true;
}

void Shell::groupSelection() {
    std::vector<std::uint64_t> entities;
    for (const runtime::Entity entity : selection_) {
        if (const auto found = document_->ids().ids.find(entity.packed());
            found != document_->ids().ids.end()) {
            entities.push_back(found->second);
        }
    }
    std::vector<std::uint64_t> instances;
    for (const runtime::PrefabInstance& each : document_->metadata().prefabs) {
        if (std::ranges::any_of(document_->entitiesOf(each.id), [&](runtime::Entity entity) {
                return std::ranges::contains(selection_, entity);
            })) {
            instances.push_back(each.id);
        }
    }
    const std::string title = say("Group", "分组");
    actions_.emplace_back(TextEdit{
        .info = {.name = say("Group", "编组")},
        .change = [title, entities = std::move(entities),
                   instances = std::move(instances)](const std::string& scene) {
            return editor::addGroup(scene, title).and_then([&](const std::string& now) {
                return runtime::parseSceneMetadata(now).and_then([&](const auto& metadata) {
                    return moveToGroup(now, metadata.groups.back().id, entities, instances);
                });
            });
        }});
}

bool Shell::prefabCommand(std::string_view id) {
    const auto* instance = selectedInstance();
    if (id == "group") {
        groupSelection();
    } else if (id == "ungroup") {
        actions_.emplace_back(TextEdit{.info = {.name = say("Ungroup", "取消编组")},
                                       .change = [group = group_](const std::string& scene) {
                                           return removeGroup(scene, group);
                                       }});
        group_ = 0;
    } else if (id == "make-prefab") {
        ask(Question::PrefabName, say("Make a prefab", "做成 prefab"),
            say("The selection becomes a scene of its own, and an instance of it takes its place. "
                "Its name:",
                "所选内容会成为单独的场景，原处换成它的一个实例。名称："),
            selection_.empty() ? std::string() : nameOf(selection_));
    } else if (id == "open-prefab") {
        actions_.emplace_back(OpenScene{instance->prefab});
    } else if (id == "apply-prefab") {
        actions_.emplace_back(ApplyOverrides{instance->id});
    } else if (id == "revert-prefab") {
        actions_.emplace_back(TextEdit{.info = {.name = say("Revert overrides", "还原覆盖")},
                                       .change = [id = instance->id](const std::string& scene) {
                                           return revertPrefabOverride(scene, id);
                                       }});
    } else {
        return false;
    }
    return true;
}

bool Shell::panelCommand(std::string_view id) {
    const std::map<std::string_view, Page> pages{{"toggle-gallery", Page::Components},
                                                 {"toggle-data", Page::Data},
                                                 {"toggle-docking", Page::Docking}};
    const std::map<std::string_view, std::string_view> shown{
        {"toggle-outliner", "outliner"}, {"toggle", "inspector"},
        {"toggle-assets", "assets"},     {"toggle-document", "document"},
        {"toggle-console", "console"},   {"toggle-profiler", "profiler"},
        {"toggle-agents", "agents"}};
    if (const auto page = pages.find(id); page != pages.end()) {
        togglePage(page->second);
    } else if (const auto panel = shown.find(id); panel != shown.end()) {
        togglePanel(panel->second);
    } else if (id == "full" || id == "toggle-full") {
        full_ = !full_;
    } else if (id == "reset-panels") {
        dock_.setLayout(defaultLayout());
    } else {
        return false;
    }
    moved_ = true;
    return true;
}

void Shell::openPanel(std::string_view panel) {
    if (!panelShown(panel)) {
        togglePanel(panel);
    }
    moved_ = true;
}

void Shell::rename() {
    if (group_ != 0 || selectedInstance() != nullptr) {
        askName();
        return;
    }
    openPanel("inspector");
    renameNext_ = true;
    revealNext_ = "Name";
}

bool Shell::command(std::string_view id) {
    if (viewCommand(id) || projectCommand(id) || prefabCommand(id) || panelCommand(id)) {
        return true;
    }
    if (auto action = actionOf(id)) {
        actions_.push_back(std::move(*action));
    } else if (id == "scene-camera") {
        cameraReset_ = true;
    } else if (id == "reset" || id == "reset-exposure") {
        setExposure(0);
        tree_.setValue(tree_.find("exposure"), 0.5F);
    } else if (id == "find") {
        openPanel("outliner");
        findNext_ = true;
    } else if (id == "rename") {
        rename();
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
