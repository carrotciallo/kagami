// SPDX-License-Identifier: Apache-2.0
#include "shell.hpp"

#include "prefab_edits.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <iterator>
#include <utility>

namespace kagami::editor {
namespace {
namespace ui = render_2d;
using ui::UiNodeId;

/// Of the panels, with an outliner that fills a window of 4K at scale 1 and an inspector of an
/// entity with everything.
constexpr std::uint32_t kNodes = 8192;
constexpr float kStops = 4.0F; ///< The slider goes this far to both sides.

/// Of UTF-8, whatever the system uses.
[[nodiscard]] std::filesystem::path pathOf(std::string_view text) {
    return std::u8string(text.begin(), text.end());
}

/// Of an edit or the end of its drag; 0 for one that stands alone, and for other actions.
[[nodiscard]] std::uint64_t groupOf(const Action& action) {
    if (const auto* cancel = std::get_if<CancelDrag>(&action)) {
        return cancel->group;
    }
    if (const auto* edit = std::get_if<SceneEdit>(&action)) {
        return edit->info.group;
    }
    const auto* text = std::get_if<TextEdit>(&action);
    return text != nullptr ? text->info.group : 0;
}

} // namespace

Shell::Shell(const runtime::Registry& scene, std::string_view title, const ui::FontLibrary& fonts,
             std::span<const ui::FontId> chain, ui::FontId numbers, Language language)
    : scene_(&scene), language_(language),
      tree_(fonts, chain,
            kNodes + widgets::Gallery::kNodes + widgets::DataGallery::kNodes +
                widgets::DockGallery::kNodes,
            numbers) {
    tree_.setPointerFocusRing(false);
    addShortcuts();
    buildStage();
    buildExposure();
    buildOutliner();
    buildInspector();
    buildTray();
    buildBar(title);
    if (scene.size() != 0) {
        selection_ = {*scene.entities().begin()};
    }
    reload();
}

std::string Shell::say(std::string_view english, std::string_view chinese) const {
    return editor::say(language_, english, chinese);
}

void Shell::setScene(const runtime::Registry& scene, const SceneDocument* document,
                     std::string_view title) {
    scene_ = &scene;
    document_ = document;
    selection_.clear();
    group_ = 0;
    inspector_.setScene(scene);
    sceneView_.setScene(scene, document);
    if (!title.empty()) {
        tree_.setText(tree_.find("brand"), std::string(title));
    }
    reload();
}

std::string Shell::modeText() const {
    switch (play_) {
    case PlayState::None:
        return say("Editing", "编辑");
    case PlayState::Running:
        return say("Playing", "试玩中");
    case PlayState::Paused:
        return say("Paused", "已暂停");
    }
    std::unreachable();
}

void Shell::showPlay(PlayState state, bool program) {
    program_ = program;
    if (std::exchange(play_, state) != state) {
        reload();
    }
    dirty_ = true;
}

void Shell::reload() {
    std::erase_if(selection_, [&](runtime::Entity entity) { return !scene_->alive(entity); });
    tree_.setText(tree_.find("mode"),
                  std::format("{}   {}", modeText(),
                              language_ == Language::Chinese
                                  ? std::format("{} 个实体", scene_->size())
                                  : std::format("{} entities", scene_->size())));
    showRows();
    showSelection();
}

renderer::TargetRect Shell::sceneRect() const {
    const auto rect = tree_.rect(view_);
    if (!rect) {
        return {};
    }
    const auto clip = [](float at, std::uint32_t most) {
        return static_cast<std::uint32_t>(
            std::clamp(std::round(at), 0.0F, static_cast<float>(most)));
    };
    const std::uint32_t left = clip(rect->x, viewport_.width);
    const std::uint32_t top = clip(rect->y, viewport_.height);
    return {.x = left,
            .y = top,
            .extent = {.width = clip(rect->x + rect->width, viewport_.width) - left,
                       .height = clip(rect->y + rect->height, viewport_.height) - top}};
}

Result<void> Shell::setPanels(std::string_view text) {
    std::vector<std::string> ids;
    for (const widgets::DockPanel& panel : panels()) {
        ids.push_back(panel.id);
    }
    auto layout = widgets::DockLayout::parse(text, ids);
    if (!layout) {
        return std::unexpected(layout.error());
    }
    // A layout of an older version does not know a panel, which joins those at the bottom then.
    for (const std::string_view panel : kTrayPanels) {
        const auto tray = layout->groupOf("assets");
        if (!text.contains(panel) && tray) {
            layout->dock(
                std::string(panel),
                widgets::DockInto{.node = *tray, .index = layout->group(*tray).tabs.size()});
            layout->setOpen(panel, false);
        }
    }
    dock_.setLayout(std::move(*layout));
    moved_ = true;
    return {};
}

std::vector<Action> Shell::takeActions() {
    inspector_.forget(); // The world takes them now.
    std::ranges::move(documents_->takeActions(), std::back_inserter(actions_));
    return std::exchange(actions_, {});
}

void Shell::show(const DocumentState& state) {
    if (std::exchange(state_, state) != state) {
        // A dot, as other programs mark a file that is not saved.
        tree_.setPaint(tree_.find("modified"),
                       {.fill = state.modified ? theme::kAccent : 0U, .radius = 3.0F});
        dirty_ = true;
    }
}

void Shell::showProject(ProjectState project) {
    project_ = std::move(project);
    dirty_ = true;
}

void Shell::tell(std::string text, widgets::Toasts::Tone tone) {
    toasts_.show(std::move(text), tone);
    dirty_ = true;
}

void Shell::askOverwrite(const Save& save) {
    save_ = save;
    overwriteDialog_.open();
    dirty_ = true;
}

void Shell::askLeave() {
    if (quitDialog_.isOpen() || overwriteDialog_.isOpen()) {
        return; // One question at a time.
    }
    quitDialog_.open();
    dirty_ = true;
}

void Shell::askRecover(std::string_view edit) {
    recoverDialog_.ask(say("Restore the changes?", "恢复更改吗？"),
                       say("The editor closed before this scene was saved. Its last change was: ",
                           "上次关闭编辑器时这个场景还没有保存。最后一次更改是：") +
                           std::string(edit));
    dirty_ = true;
}

bool Shell::answer(const ui::UiEvent& event) {
    if (const auto chosen = quitDialog_.handle(event)) {
        if (*chosen == "quit-save") {
            actions_.emplace_back(Save{.leave = true});
        } else if (*chosen == "quit-discard") {
            actions_.emplace_back(Leave{});
        }
        return true;
    }
    if (const auto chosen = recoverDialog_.handle(event)) {
        actions_.emplace_back(Recover{.restore = *chosen == "recover-restore"});
        return true;
    }
    if (const auto chosen = question_.handle(event)) {
        if (*chosen == "question-ok") {
            answered(question_.input());
        }
        return true;
    }
    if (const auto chosen = overwriteDialog_.handle(event)) {
        if (*chosen == "overwrite-save") {
            actions_.emplace_back(
                Save{.overwrite = true, .leave = save_.leave, .document = save_.document});
        }
        return true;
    }
    return false;
}

void Shell::ask(Question question, std::string title, std::string text, std::string input) {
    asked_ = question;
    question_.ask(std::move(title), std::move(text), std::move(input));
    dirty_ = true;
}

void Shell::askName() {
    if (group_ != 0) {
        const auto& groups = document_->metadata().groups;
        ask(Question::GroupName, say("Rename the group", "重命名分组"), say("Name:", "名称："),
            std::ranges::find(groups, group_, &runtime::SceneGroup::id)->name);
    } else {
        ask(Question::InstanceName, say("Rename the instance", "重命名实例"),
            say("Name:", "名称："), nameOf(*selectedInstance()));
    }
}

void Shell::answered(const std::string& text) {
    if (text.empty()) {
        return;
    }
    const auto create = [&](ProjectTemplate kind) {
        actions_.emplace_back(NewProject{.kind = kind, .directory = pathOf(text)});
    };
    switch (asked_) {
    case Question::SceneName:
        actions_.emplace_back(NewScene{text});
        return;
    case Question::MaterialName:
        actions_.emplace_back(NewMaterial{text});
        return;
    case Question::ProjectPath:
        actions_.emplace_back(OpenProject{pathOf(text)});
        return;
    case Question::PackagePath:
        actions_.emplace_back(MakePackages{pathOf(text)});
        return;
    case Question::EmptyProject:
        create(ProjectTemplate::Empty);
        return;
    case Question::RoomProject:
        create(ProjectTemplate::LitRoom);
        return;
    case Question::DioramaProject:
        create(ProjectTemplate::DioramaStarter);
        return;
    case Question::PrefabName:
        actions_.emplace_back(MakePrefab{.entities = selection_, .name = text});
        return;
    case Question::GroupName:
        actions_.emplace_back(TextEdit{.info = {.name = say("Rename", "重命名")},
                                       .change = [group = group_, text](const std::string& scene) {
                                           return renameGroup(scene, group, text);
                                       }});
        return;
    case Question::InstanceName:
        if (const auto* instance = selectedInstance()) {
            actions_.emplace_back(
                TextEdit{.info = {.name = say("Rename", "重命名")},
                         .change = [id = instance->id, text](const std::string& scene) {
                             return renamePrefabInstance(scene, id, text);
                         }});
        }
        return;
    }
}

void Shell::setExposure(float offset) {
    offset_ = offset;
    tree_.setText(tree_.find("ev"), std::format("{:+.2f} EV", offset));
}

void Shell::showLight(std::optional<float> nits, float ev100) {
    meter_->show(nits, ev100);
    dirty_ = true;
}

void Shell::showReference(float done) {
    const bool compare = sceneView_.settings().compare;
    if (std::exchange(comparison_, compare ? std::optional(done) : std::nullopt) == comparison_) {
        return;
    }
    const std::string name = say("Reference", "参考");
    tree_.setShown(tree_.find("compare-strip"), compare);
    tree_.setText(tree_.find("compare-reference"),
                  done < 1.0F ? std::format("{} {:.0f}%", name, done * 100.0F) : name);
    dirty_ = true;
}

void Shell::activate(std::string_view id) {
    constexpr std::string_view kContext = "context-"; // Two menus cannot share the ids.
    if (command(id.starts_with(kContext) ? id.substr(kContext.size()) : id)) {
        return;
    }
    if (id == "file") {
        fileMenu_.openBelow(tree_.find(id));
    } else if (id == "edit") {
        editMenu_.openBelow(tree_.find(id));
    } else if (id == "create") {
        createMenu_.openBelow(tree_.find(id));
    } else if (id == "game") {
        playMenu_.openBelow(tree_.find(id));
    } else if (id == "view") {
        viewMenu_.openBelow(tree_.find(id));
    }
}

void Shell::setSources(std::vector<SourceAsset> sources) {
    documents_->setSources(sources);
    assets_->setSources(std::move(sources));
    dirty_ = true;
}

void Shell::showPicture(const std::string& image) {
    assets_->showPreview(image);
    documents_->showPreview(image);
}

bool Shell::editsDocument() const {
    return inDocument_ && panelShown("document");
}

bool Shell::overPanel() const {
    const UiNodeId hovered = tree_.hovered();
    return hovered.isValid() && hovered != root_ && hovered != stage_ && hovered != view_ &&
           !dock_.overCenter();
}

void Shell::askReplacement(const SourceAsset& asset) {
    std::vector<widgets::MenuItem> items;
    for (const SourceAsset& other : assets_->sources()) {
        if (other.kind == asset.kind && other.guid != asset.guid && !other.guid.isNull()) {
            items.push_back({.id = toString(other.guid),
                             .title = other.relativePath,
                             .icon = iconOfKind(other.kind)});
        }
    }
    picker_.setItems(items);
    picked_ = {.what = Picked::What::Replacement, .asset = asset.guid};
    picker_.open(static_cast<float>(viewport_.width / viewport_.scale));
    dirty_ = true;
}

void Shell::showFrame(const renderer::GpuStats& stats, double timestampPeriodNs,
                      float milliseconds) {
    profiler_->push(milliseconds);
    if (panelShown("profiler")) {
        // The numbers come with the frames of the scene, and 60 of those are a second.
        dirty_ = profiler_->update(stats, timestampPeriodNs, 1.0F / 60.0F) || dirty_;
    }
}

void Shell::placeCarried(std::string_view node) {
    const SourceAsset* asset = assets_->carried(node);
    const auto at = tree_.pointerIn(view_);
    if (asset == nullptr || !at) {
        return;
    }
    const platform::Extent extent = sceneRect().extent;
    const auto pixel = [](float part, std::uint32_t size) {
        return static_cast<std::uint32_t>(std::clamp(part, 0.0F, 1.0F) *
                                          static_cast<float>(std::max(size, 1U) - 1U));
    };
    actions_.emplace_back(Pick{.pixel = {pixel(at->x, extent.width), pixel(at->y, extent.height)},
                               .place = asset->guid});
}

bool Shell::handlePanels(const ui::UiEvent& event) {
    if (event.kind == ui::UiEventKind::Drop && event.id == "scene") {
        placeCarried(std::get<std::string>(event.value));
        return true;
    }
    const bool used = assets_->handle(event) || documents_->handle(event) ||
                      console_->handle(event) || agents_->handle(event) || profiler_->handle(event);
    if (auto items = documents_->takeQuestion()) {
        picker_.setItems(*items);
        picked_ = {.what = Picked::What::Document};
        picker_.open(static_cast<float>(viewport_.width / viewport_.scale));
    }
    for (Action& action : assets_->takeActions()) {
        // A name has to be asked for first.
        if (const auto* asset = std::get_if<AssetAction>(&action);
            asset != nullptr && asset->kind == AssetAction::Kind::NewMaterial) {
            ask(Question::MaterialName, say("New material", "新建材质"), say("Its name:", "名称："),
                "");
        } else {
            actions_.push_back(std::move(action));
        }
    }
    std::ranges::move(console_->takeActions(), std::back_inserter(actions_));
    std::ranges::move(agents_->takeActions(), std::back_inserter(actions_));
    return used;
}

void Shell::showDropped(const platform::FileDropEvent& drop) {
    const std::filesystem::path& first = drop.paths.front();
    std::error_code error;
    if (std::filesystem::is_directory(first, error) ||
        first.filename().string().ends_with(".game.json")) {
        actions_.emplace_back(OpenProject{first});
    } else {
        actions_.emplace_back(Import{drop.paths});
    }
}

void Shell::handle(const ui::UiEvent& action) {
    if (dock_.handle(action)) {
        moved_ = true;
        return;
    }
    if (answer(action)) {
        return;
    }
    if (handlePickers(action)) {
        return;
    }
    if (handlePanels(action)) {
        return;
    }
    handleInspector(action);
    if (const auto change = rows_->handle(action)) {
        handleRows(*change);
    }
    gallery_->handle(action);
    data_->handle(action);
    docking_->handle(action);
    auto chosen = fileMenu_.handle(action);
    chosen = chosen ? chosen : editMenu_.handle(action);
    chosen = chosen ? chosen : createMenu_.handle(action);
    chosen = chosen ? chosen : contextMenu_.handle(action);
    chosen = chosen ? chosen : playMenu_.handle(action);
    chosen = chosen ? chosen : viewMenu_.handle(action);
    chosen = chosen ? chosen : palette_.handle(action);
    chosen = chosen ? chosen : toolBar_->handle(action);
    if (chosen) {
        activate(*chosen);
    } else if (action.kind == ui::UiEventKind::Activate) {
        activate(action.id);
    }
    if (filter_->handle(action)) {
        showRows();
    } else if (action.kind == ui::UiEventKind::ValueChanged && action.id == "exposure") {
        setExposure((std::get<float>(action.value) - 0.5F) * 2.0F * kStops);
    } else if (action.kind == ui::UiEventKind::ValueChanged && action.id == "compare-split") {
        sceneView_.settings().split = std::get<float>(action.value);
    }
}

bool Shell::route(const platform::WindowEventPayload& event) {
    if (const auto* drop = std::get_if<platform::FileDropEvent>(&event)) {
        showDropped(*drop);
        return true;
    }
    bool used = tree_.route(event);
    if (const auto* paste = std::get_if<platform::PasteEvent>(&event); paste != nullptr && !used) {
        actions_.emplace_back(PasteText{paste->utf8}); // No text field has asked for it.
        used = true;
    }
    // Buttons and the wheel do not reach the camera through a panel; releases do, for a look that
    // started over the scene.
    const auto* button = std::get_if<platform::MouseButtonEvent>(&event);
    if (button != nullptr && button->pressed && tree_.hovered().isValid()) {
        // A menu or a list over the panels changes nothing.
        for (UiNodeId node = tree_.hovered(); node.isValid(); node = tree_.parent(node)) {
            if (node == stage_ || std::ranges::any_of(panels(), [&](const auto& panel) {
                    return node == dock_.body(panel.id);
                })) {
                inDocument_ = node == dock_.body("document");
                break;
            }
        }
    }
    used = used || (((button != nullptr && button->pressed) ||
                     std::holds_alternative<platform::ScrollEvent>(event)) &&
                    overPanel());
    const auto* key = std::get_if<platform::KeyEvent>(&event);
    if (!used || key != nullptr) { // The viewport follows Control and Shift.
        used = routeView(event) || used;
    }
    if (!used && key != nullptr && key->pressed && key->key == platform::KeyCode::Escape) {
        used = grid_->cancel();
    }
    dirty_ = dirty_ || used || std::holds_alternative<platform::FocusEvent>(event);
    for (const ui::UiEvent& action : tree_.takeEvents()) {
        dirty_ = true;
        handle(action);
    }
    return used;
}

bool Shell::routeView(const platform::WindowEventPayload& event) {
    if (play_ == PlayState::Running) {
        return false; // The scene is that of the game.
    }
    const bool used = sceneView_.route(event, selection_, tree_.hovered().isValid() && !overPanel(),
                                       say("Move with the tool", "用工具移动"));
    for (Action& action : sceneView_.takeActions()) {
        // Of the steps of a drag since the last frame only the newest counts.
        std::erase_if(actions_, [&](const Action& older) {
            return (older.index() == action.index() ||
                    std::holds_alternative<CancelDrag>(action)) &&
                   groupOf(action) != 0 && groupOf(older) == groupOf(action);
        });
        actions_.push_back(std::move(action));
    }
    if (const auto hit = sceneView_.takeIconHit()) {
        showPicked(hit->entity, hit->extend);
    }
    dirty_ = sceneView_.takeChanged() || dirty_;
    return used;
}

bool Shell::layout(platform::ResizeEvent viewport, float seconds) {
    if (viewport.width != viewport_.width || viewport.height != viewport_.height ||
        viewport.scale != viewport_.scale) {
        viewport_ = viewport;
        moved_ = true;
    }
    dirty_ = toasts_.update(seconds) || dirty_;
    dirty_ = hints_.update(seconds) || dirty_;
    for (widgets::Menu* menu : {&fileMenu_, &editMenu_, &createMenu_, &playMenu_, &viewMenu_}) {
        dirty_ = menu->update(seconds) || dirty_;
    }
    dirty_ = gallery_->update(seconds) || dirty_;
    dirty_ = data_->update() || dirty_;
    dirty_ = rows_->update() || dirty_;
    dirty_ = assets_->update() || dirty_;
    dirty_ = documents_->update() || dirty_;
    dirty_ = console_->update() || dirty_;
    dirty_ = agents_->update() || dirty_;
    dirty_ = docking_->update(viewport.scale) || dirty_;
    dock_.setDocked(!full_);
    dirty_ = dock_.update(dockArea()) || dirty_;
    const bool moving = tree_.advance(seconds);
    if (dirty_ || moved_) {
        showCommands();
    }
    if (std::exchange(moved_, false)) {
        place();
        if (!revealNext_.empty()) {
            grid_->reveal(std::exchange(revealNext_, {}), static_cast<float>(viewport.scale));
            tree_.layout(viewport);
        }
        // It was in no place before, so it could not take the focus.
        dirty_ = std::exchange(findNext_, false) && tree_.focus(tree_.find("filter")) &&
                 tree_.selectAll(tree_.find("filter"));
        dirty_ = (std::exchange(renameNext_, false) && grid_->edit("Name.value")) || dirty_;
        return true;
    }
    if (std::exchange(dirty_, false)) {
        tree_.layout(viewport);
        return true;
    }
    return moving;
}
} // namespace kagami::editor
