// SPDX-License-Identifier: Apache-2.0
// The panel for the fields of what is selected; inspector.cpp has what they mean.
#include "shell.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

namespace kagami::editor {
namespace {
namespace ui = render_2d;
using ui::UiEventKind;

/// The steps of one drag, or of typing a color, are undone together.
bool isStep(const ui::UiEvent& event, const widgets::PropertyEdit& change) {
    return event.kind == UiEventKind::Drag || event.kind == UiEventKind::Point ||
           (event.kind == UiEventKind::ValueChanged && change.value &&
            std::holds_alternative<widgets::Color>(*change.value));
}
} // namespace

void Shell::buildInspector() {
    Kit kit(tree_);
    const auto panel = kit.add(dock_.body("inspector"), {.id = "inspector", .style = {.grow = 1}});
    const auto head = kit.add(panel, {.id = "inspector-head",
                                      .style = {.paddingX = 12,
                                                .gap = 8,
                                                .direction = ui::UiDirection::Row,
                                                .crossAlign = ui::UiAlign::Center},
                                      .height = 44});
    kit.icon(head, "selection-icon", icons::kEntity, theme::kAccent);
    kit.add(head, {.kind = ui::UiKind::Text,
                   .id = "selection",
                   .style = {.grow = 1},
                   .width = 1,
                   .textStyle = {theme::kPrimary, 14},
                   .maxLines = 1});
    kit.number(head, "kind", "", theme::kSecondary);
    hints_.add(kit.iconButton(head, "add", icons::kAdd), say("Add a component", "添加组件"));
    grid_ = std::make_unique<widgets::PropertyGrid>(tree_, panel, "field");
}

void Shell::showSelection() {
    const bool any = !selection_.empty();
    std::string title = say("Scene", "场景");
    if (any) {
        title = labelOf(*scene_, selection_.back());
        if (selection_.size() > 1) {
            title += std::format(" +{}", selection_.size() - 1);
        }
    }
    tree_.setText(tree_.find("selection"), std::move(title));
    tree_.setText(tree_.find("kind"),
                  any ? std::format("id {}", selection_.back().index()) : std::string());
    tree_.setIcon(tree_.find("selection-icon"),
                  any ? iconOf(*scene_, selection_.back()) : icons::kCamera);
    tree_.setShown(tree_.find("add"), any);
    grid_->show(inspector_.sections(selection_));
    dirty_ = true;
    moved_ = moved_ || full_; // There the panel is as high as its rows.
}

void Shell::setAssets(std::vector<AssetName> assets) {
    inspector_.setAssets(std::move(assets));
    showSelection();
}

void Shell::change(SceneEdit edit) {
    if (edit.edit.components.empty() && edit.edit.resources.empty()) {
        return;
    }
    inspector_.expect(edit.edit);
    // The steps of a drag change the same fields.
    auto* last = actions_.empty() ? nullptr : std::get_if<SceneEdit>(&actions_.back());
    if (edit.info.group != 0 && last != nullptr && last->info.group == edit.info.group) {
        *last = std::move(edit);
    } else {
        actions_.emplace_back(std::move(edit));
    }
    showSelection();
}

void Shell::openPicker(std::string property, std::string component) {
    picker_.setItems(inspector_.choices(property));
    picked_ = {.property = std::move(property), .component = std::move(component)};
    picker_.open(static_cast<float>(viewport_.width / viewport_.scale));
}

void Shell::openComponents() {
    for (const widgets::MenuItem& item : inspector_.components()) {
        components_.setEnabled(item.id, inspector_.canAdd(selection_, item.id));
    }
    components_.open(static_cast<float>(viewport_.width / viewport_.scale));
}

void Shell::reveal(std::string_view section) {
    revealNext_ = section;
    moved_ = true;
}

bool Shell::handlePickers(const ui::UiEvent& event) {
    if (const auto component = components_.handle(event)) {
        if (auto needed = Inspector::neededBy(*component)) {
            openPicker(std::move(*needed), *component);
        } else {
            change(inspector_.add(selection_, *component));
            reveal(*component);
        }
        return true;
    }
    if (const auto choice = picker_.handle(event)) {
        if (picked_.component.empty()) {
            change(inspector_.choose(selection_, picked_.property, *choice));
        } else {
            change(inspector_.add(selection_, picked_.component, *choice));
            reveal(picked_.component);
        }
        return true;
    }
    return false;
}

void Shell::handleInspector(const ui::UiEvent& event) {
    const auto edited = grid_->handle(event);
    if (!edited) {
        // Whatever comes between them ends a drag.
        const bool step = event.kind == UiEventKind::Drag || event.kind == UiEventKind::Point ||
                          event.kind == UiEventKind::ValueChanged;
        drag_ += step ? 0U : 1U;
        return;
    }
    if (edited->value && std::holds_alternative<widgets::Reference>(*edited->value)) {
        openPicker(edited->id, {});
        return;
    }
    auto edit = inspector_.edit(selection_, *edited);
    if (!edit) {
        tell(edit.error().message, widgets::Toasts::Tone::Warning);
        showSelection();
        return;
    }
    edit->info.group = isStep(event, *edited) ? drag_ : 0;
    change(std::move(*edit));
}

} // namespace kagami::editor
