// SPDX-License-Identifier: Apache-2.0
// The entities of the scene as rows, and which of them are selected.
#include "shell.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

namespace kagami::editor {
namespace {
namespace ui = render_2d;
using widgets::Table;

/// Keys of the rows above the entities of a kind. No entity has them: its generation is not 0.
enum class Group : std::uint8_t { Models, Lights, Others };
constexpr Table::Key kScene = 3; ///< Of the row for the scene itself.

Group groupOf(const runtime::Registry& scene, runtime::Entity entity) {
    if (scene.get<runtime::Light>(entity) != nullptr) {
        return Group::Lights;
    }
    return scene.get<runtime::Model>(entity) != nullptr ? Group::Models : Group::Others;
}
} // namespace

std::string Shell::nameOf(std::span<const runtime::Entity> entities) const {
    const std::string first = labelOf(*scene_, entities.front());
    return entities.size() == 1 ? first : std::format("{} +{}", first, entities.size() - 1);
}

void Shell::buildOutliner() {
    widgets::Kit kit(tree_);
    const auto panel = kit.add(dock_.body("outliner"), {.id = "outliner", .style = {.grow = 1}});
    const auto search = kit.add(panel, {.id = "search", .style = {.padding = 8}});
    filter_ = std::make_unique<widgets::SearchField>(tree_, search, "filter",
                                                     say("Find by name", "按名称查找"));
    kit.add(panel, {.kind = ui::UiKind::Text,
                    .id = "empty",
                    .style = {.padding = 8, .paddingX = 4},
                    .text = say("Nothing with this name", "没有匹配的名称"),
                    .textStyle = {theme::kSecondary, theme::kFont},
                    .shown = false});
    rows_ = std::make_unique<Table>(
        tree_, panel,
        Table::Desc{.id = "row", .columns = {{}}, .header = false, .tree = true, .multiple = true});
}

void Shell::showRows() {
    const std::string& filter = filter_->text();
    const std::array titles{say("Models", "模型"), say("Lights", "光照"), say("Other", "其他")};
    std::array<std::vector<Table::Row>, titles.size()> groups;
    for (const runtime::Entity entity : scene_->entities()) {
        std::string name = labelOf(*scene_, entity);
        if (name.contains(filter)) {
            groups.at(std::to_underlying(groupOf(*scene_, entity)))
                .push_back({.key = entity.packed(),
                            .cells = {std::move(name)},
                            .icon = iconOf(*scene_, entity),
                            .level = 1});
        }
    }
    std::vector<Table::Row> rows;
    if (filter.empty()) {
        rows.push_back({.key = kScene, .cells = {say("Scene", "场景")}, .icon = icons::kCamera});
    }
    for (std::size_t i = 0; i < groups.size(); ++i) {
        std::vector<Table::Row>& group = groups.at(i);
        // A search finds what is in closed groups too, so its result has none.
        if (!filter.empty()) {
            for (Table::Row& row : group) {
                row.level = 0;
            }
        } else if (!group.empty()) {
            rows.push_back(
                {.key = i, .cells = {std::format("{} ({})", titles.at(i), group.size())}});
        }
        std::ranges::move(group, std::back_inserter(rows));
    }
    tree_.setShown(tree_.find("empty"), rows.empty());
    rows_->setRows(std::move(rows));
    markRows();
}

void Shell::markRows() {
    std::vector<Table::Key> keys;
    keys.reserve(selection_.size());
    for (const runtime::Entity entity : selection_) {
        keys.push_back(entity.packed());
    }
    if (keys.empty()) {
        keys.push_back(kScene);
    }
    rows_->mark(keys);
    dirty_ = true;
}

void Shell::select(std::vector<runtime::Entity> entities) {
    selection_ = std::move(entities);
    if (!selection_.empty() && rows_->has(selection_.back().packed())) {
        rows_->select(selection_.back().packed());
    }
    markRows();
    showSelection();
}

void Shell::handleRows(const Table::Event& event) {
    switch (event.change) {
    case Table::Change::Menu:
    case Table::Change::Selection:
        selection_.clear();
        for (const runtime::Entity entity : scene_->entities()) {
            if (rows_->selection().contains(entity.packed())) {
                selection_.push_back(entity);
            }
        }
        // The inspector shows the row that was clicked last.
        if (const auto last = rows_->current()) {
            std::ranges::stable_partition(
                selection_, [&](runtime::Entity entity) { return entity.packed() != *last; });
        }
        if (selection_.empty()) {
            markRows(); // The row of a group stands for the scene.
        }
        showSelection();
        if (event.change == Table::Change::Menu) {
            contextMenu_.openAtPointer();
        }
        return;
    case Table::Change::Open:
    case Table::Change::Sort:
    case Table::Change::Move:
        return;
    }
}

} // namespace kagami::editor
