// SPDX-License-Identifier: Apache-2.0
#include "shell.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <utility>

namespace kagami::editor {
namespace {
namespace ui = render_2d;
using ui::UiNodeId;

/// Of the panels, with an outliner that fills a window of 4K at scale 1 and an inspector of an
/// entity with everything.
constexpr std::uint32_t kNodes = 8192;
constexpr float kStops = 4.0F; ///< The slider goes this far to both sides.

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
    buildBar(title);
    if (scene.size() != 0) {
        selection_ = {*scene.entities().begin()};
    }
    reload();
}

std::string Shell::say(std::string_view english, std::string_view chinese) const {
    return std::string(language_ == Language::Chinese ? chinese : english);
}

void Shell::reload() {
    std::erase_if(selection_, [&](runtime::Entity entity) { return !scene_->alive(entity); });
    tree_.setText(tree_.find("mode"),
                  std::format("{}   {}", say("Paused", "已暂停"),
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
    dock_.setLayout(std::move(*layout));
    moved_ = true;
    return {};
}

std::vector<Action> Shell::takeActions() {
    inspector_.forget(); // The world takes them now.
    return std::exchange(actions_, {});
}

void Shell::show(const DocumentState& state) {
    if (std::exchange(document_, state) != state) {
        // A dot, as other programs mark a file that is not saved.
        tree_.setPaint(tree_.find("modified"),
                       {.fill = state.modified ? theme::kAccent : 0U, .radius = 3.0F});
        dirty_ = true;
    }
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

void Shell::askQuit() {
    if (quitDialog_.isOpen() || overwriteDialog_.isOpen()) {
        return; // One question at a time.
    }
    quitDialog_.open();
    dirty_ = true;
}

bool Shell::answer(const ui::UiEvent& event) {
    if (const auto chosen = quitDialog_.handle(event)) {
        if (*chosen == "quit-save") {
            actions_.emplace_back(Save{.quit = true});
        } else if (*chosen == "quit-discard") {
            actions_.emplace_back(Quit{.discard = true});
        }
        return true;
    }
    if (const auto chosen = overwriteDialog_.handle(event)) {
        if (*chosen == "overwrite-save") {
            actions_.emplace_back(Save{.overwrite = true, .quit = save_.quit});
        }
        return true;
    }
    return false;
}

void Shell::setExposure(float offset) {
    offset_ = offset;
    tree_.setText(tree_.find("ev"), std::format("{:+.2f} EV", offset));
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
    } else if (id == "view") {
        viewMenu_.openBelow(tree_.find(id));
    }
}

bool Shell::overPanel() const {
    const UiNodeId hovered = tree_.hovered();
    return hovered.isValid() && hovered != root_ && hovered != stage_ && hovered != view_ &&
           !dock_.overCenter();
}

void Shell::showDropped(const platform::FileDropEvent& drop) {
    const std::u8string first = drop.paths.front().filename().u8string();
    std::string name(first.begin(), first.end());
    if (drop.paths.size() > 1) {
        name += std::format(" +{}", drop.paths.size() - 1);
    }
    tell(name + say(": files cannot be imported yet", "：还不能导入文件"),
         widgets::Toasts::Tone::Warning);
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
    used = used || (((button != nullptr && button->pressed) ||
                     std::holds_alternative<platform::ScrollEvent>(event)) &&
                    overPanel());
    const auto* key = std::get_if<platform::KeyEvent>(&event);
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

bool Shell::layout(platform::ResizeEvent viewport, float seconds) {
    if (viewport.width != viewport_.width || viewport.height != viewport_.height ||
        viewport.scale != viewport_.scale) {
        viewport_ = viewport;
        moved_ = true;
    }
    dirty_ = toasts_.update(seconds) || dirty_;
    dirty_ = hints_.update(seconds) || dirty_;
    for (widgets::Menu* menu : {&fileMenu_, &editMenu_, &createMenu_, &viewMenu_}) {
        dirty_ = menu->update(seconds) || dirty_;
    }
    dirty_ = gallery_->update(seconds) || dirty_;
    dirty_ = data_->update() || dirty_;
    dirty_ = rows_->update() || dirty_;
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
