// SPDX-License-Identifier: Apache-2.0
// The entities of the scene as rows, and which of them are selected.
#include "prefab_edits.hpp"
#include "shell.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <memory>
#include <unordered_set>
#include <utility>

namespace kagami::editor {
namespace {
namespace ui = render_2d;
using widgets::Table;

/// Keys of the rows above the entities of a kind. No entity has them: its generation is not 0.
enum class Group : std::uint8_t { Models, Lights, Others };
constexpr Table::Key kScene = 3; ///< Of the row for the scene itself.
/// Keys of the rows for the groups and the prefab instances of the file, by their ids.
constexpr Table::Key kGroupKeys = 0x4000'0000;
constexpr Table::Key kInstanceKeys = 0x8000'0000;
constexpr Table::Key kIdBits = 0x3FFF'FFFF;

[[nodiscard]] Table::Key keyOfGroup(std::uint64_t group) {
    return kGroupKeys | (group & kIdBits);
}
[[nodiscard]] Table::Key keyOfInstance(std::uint64_t instance) {
    return kInstanceKeys | (instance & kIdBits);
}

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
    rows_ = std::make_unique<Table>(tree_, panel,
                                    Table::Desc{.id = "row",
                                                .columns = {{}},
                                                .header = false,
                                                .tree = true,
                                                .multiple = true,
                                                .carries = "entity"});
}

std::string Shell::nameOf(const runtime::PrefabInstance& instance) const {
    return instance.name.empty() ? inspector_.nameOf(instance.prefab) : instance.name;
}

Table::Row Shell::rowOf(runtime::Entity entity, std::uint8_t level) const {
    return {.key = entity.packed(),
            .cells = {labelOf(*scene_, entity)},
            .icon = iconOf(*scene_, entity),
            .level = level};
}

void Shell::addInstance(std::vector<Table::Row>& rows, const runtime::PrefabInstance& instance,
                        std::uint8_t level) {
    const Table::Key key = keyOfInstance(instance.id);
    const auto entities = document_->entitiesOf(instance.id);
    held_[key] = {entities.begin(), entities.end()};
    rows.push_back(
        {.key = key, .cells = {nameOf(instance)}, .icon = icons::kPrefab, .level = level});
    for (const runtime::Entity entity : entities) {
        rows.push_back(rowOf(entity, static_cast<std::uint8_t>(level + 1)));
    }
}

// NOLINTNEXTLINE(misc-no-recursion): groups are within groups, and the reader refuses circles.
void Shell::addGroup(std::vector<Table::Row>& rows, const runtime::SceneGroup& group,
                     std::uint8_t level) {
    const Table::Key key = keyOfGroup(group.id);
    const auto inner = static_cast<std::uint8_t>(level + 1);
    rows.push_back({.key = key, .cells = {group.name}, .icon = icons::kFolder, .level = level});
    std::vector<runtime::Entity> within;
    for (const runtime::SceneGroup& child : document_->metadata().groups) {
        if (child.parent == group.id) {
            addGroup(rows, child, inner);
            std::ranges::copy(held_[keyOfGroup(child.id)], std::back_inserter(within));
        }
    }
    for (const runtime::PrefabInstance& instance : document_->metadata().prefabs) {
        if (instance.group == group.id) {
            addInstance(rows, instance, inner);
            std::ranges::copy(document_->entitiesOf(instance.id), std::back_inserter(within));
        }
    }
    for (const std::uint64_t member : group.members) {
        if (const auto entity = document_->ids().entities.find(member);
            entity != document_->ids().entities.end()) {
            rows.push_back(rowOf(entity->second, inner));
            within.push_back(entity->second);
        }
    }
    held_[key] = std::move(within);
}

void Shell::addSource(std::vector<Table::Row>& rows) {
    rows.push_back({.key = kScene, .cells = {say("Scene", "场景")}, .icon = icons::kCamera});
    if (document_ == nullptr) {
        return;
    }
    for (const runtime::SceneGroup& group : document_->metadata().groups) {
        if (group.parent == 0) {
            addGroup(rows, group, 0);
        }
    }
    for (const runtime::PrefabInstance& instance : document_->metadata().prefabs) {
        if (instance.group == 0) {
            addInstance(rows, instance, 0);
        }
    }
}

void Shell::showRows() {
    const std::string& filter = filter_->text();
    held_.clear();
    std::vector<Table::Row> rows;
    if (filter.empty()) {
        addSource(rows);
    }
    std::unordered_set<Table::Key> placed;
    for (const Table::Row& row : rows) {
        placed.insert(row.key);
    }
    const std::array titles{say("Models", "模型"), say("Lights", "光照"), say("Other", "其他")};
    std::array<std::vector<Table::Row>, titles.size()> groups;
    for (const runtime::Entity entity : scene_->entities()) {
        // A search finds what is in closed groups too, so its result has none.
        Table::Row row = rowOf(entity, filter.empty() ? 1 : 0);
        if (row.cells.front().contains(filter) && !placed.contains(row.key)) {
            groups.at(std::to_underlying(groupOf(*scene_, entity))).push_back(std::move(row));
        }
    }
    for (std::size_t i = 0; i < groups.size(); ++i) {
        std::vector<Table::Row>& group = groups.at(i);
        if (filter.empty() && !group.empty()) {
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
    if (group_ != 0) {
        keys.push_back(keyOfGroup(group_));
    } else if (const auto* instance = selectedInstance()) {
        keys.push_back(keyOfInstance(instance->id));
    } else {
        for (const runtime::Entity entity : selection_) {
            keys.push_back(entity.packed());
        }
    }
    if (keys.empty()) {
        keys.push_back(kScene);
    }
    rows_->mark(keys);
    dirty_ = true;
}

const runtime::PrefabInstance* Shell::selectedInstance() const {
    if (document_ == nullptr || selection_.empty()) {
        return nullptr;
    }
    const auto member = document_->memberOf(selection_.back());
    if (!member) {
        return nullptr;
    }
    const auto whole = document_->entitiesOf(member->instance);
    if (whole.size() != selection_.size() ||
        !std::ranges::all_of(whole, [&](runtime::Entity entity) {
            return std::ranges::contains(selection_, entity);
        })) {
        return nullptr;
    }
    const auto& prefabs = document_->metadata().prefabs;
    return std::to_address(
        std::ranges::find(prefabs, member->instance, &runtime::PrefabInstance::id));
}

void Shell::select(std::vector<runtime::Entity> entities) {
    selection_ = std::move(entities);
    group_ = 0;
    if (!selection_.empty() && rows_->has(selection_.back().packed())) {
        rows_->select(selection_.back().packed());
    }
    markRows();
    showSelection();
}

void Shell::showPicked(runtime::Entity entity, bool extend) {
    std::vector<runtime::Entity> hit;
    if (scene_->alive(entity)) {
        hit.push_back(entity);
        // The whole instance at first; within it, a second click takes the part.
        const auto instanceOf = [&](runtime::Entity of) { // 0 for one of the scene itself
            return document_ == nullptr
                       ? 0
                       : document_->memberOf(of).value_or(SceneDocument::Member{}).instance;
        };
        const std::uint64_t instance = instanceOf(entity);
        const auto* chosen = selectedInstance();
        const bool within = chosen != nullptr && chosen->id == instance;
        const bool part = selection_.size() == 1 && instanceOf(selection_.front()) == instance;
        if (instance != 0 && !within && !part) {
            const auto whole = document_->entitiesOf(instance);
            hit.assign(whole.begin(), whole.end());
        }
    }
    if (!extend) {
        select(std::move(hit));
        return;
    }
    std::vector<runtime::Entity> now = selection_;
    const bool held = std::ranges::all_of(
        hit, [&](runtime::Entity each) { return std::ranges::contains(selection_, each); });
    if (held) {
        std::erase_if(now, [&](runtime::Entity each) { return std::ranges::contains(hit, each); });
    } else {
        std::ranges::copy_if(hit, std::back_inserter(now), [&](runtime::Entity each) {
            return !std::ranges::contains(selection_, each);
        });
    }
    select(std::move(now));
}

void Shell::selectRows() {
    selection_.clear();
    group_ = 0;
    std::unordered_set<std::uint64_t> chosen = rows_->selection();
    for (const auto& [key, entities] : held_) {
        if (rows_->selection().contains(key)) {
            for (const runtime::Entity entity : entities) {
                chosen.insert(entity.packed());
            }
        }
    }
    std::ranges::copy_if(scene_->entities(), std::back_inserter(selection_),
                         [&](runtime::Entity entity) { return chosen.contains(entity.packed()); });
    const auto last = rows_->current();
    if (last && rows_->selection().size() == 1 && document_ != nullptr) {
        const auto& groups = document_->metadata().groups;
        const auto group = std::ranges::find(
            groups, *last, [](const runtime::SceneGroup& each) { return keyOfGroup(each.id); });
        group_ = group != groups.end() ? group->id : 0;
    }
    // The inspector shows the row that was clicked last.
    if (last) {
        std::ranges::stable_partition(
            selection_, [&](runtime::Entity entity) { return entity.packed() != *last; });
    }
    if (selection_.empty() && group_ == 0) {
        markRows(); // The row of a kind stands for the scene.
    }
    showSelection();
}

void Shell::regroup(const Table::Event& event) {
    if (document_ == nullptr || !event.row) {
        return;
    }
    const runtime::SceneSourceMetadata& metadata = document_->metadata();
    const auto groupAt = [&](Table::Key key) -> std::uint64_t {
        for (const runtime::SceneGroup& group : metadata.groups) {
            const auto entity = document_->ids().ids.find(key);
            if (keyOfGroup(group.id) == key ||
                (entity != document_->ids().ids.end() &&
                 std::ranges::contains(group.members, entity->second))) {
                return group.id;
            }
        }
        return 0;
    };
    const std::uint64_t target = event.onto ? groupAt(*event.onto) : 0;
    // A row of the selection takes the others along.
    const bool many = rows_->selection().contains(*event.row);
    const auto carried = [&](Table::Key key) {
        return many ? rows_->selection().contains(key) : key == *event.row;
    };
    std::vector<std::uint64_t> entities;
    std::vector<std::uint64_t> instances;
    for (const auto& [id, entity] : document_->ids().entities) {
        if (carried(entity.packed())) {
            entities.push_back(id);
        }
    }
    for (const runtime::PrefabInstance& instance : metadata.prefabs) {
        if (carried(keyOfInstance(instance.id))) {
            instances.push_back(instance.id);
        }
    }
    if (!entities.empty() || !instances.empty()) {
        actions_.emplace_back(
            TextEdit{.info = {.name = say("Move to a group", "移到分组")},
                     .change = [target, entities = std::move(entities),
                                instances = std::move(instances)](const std::string& scene) {
                         return moveToGroup(scene, target, entities, instances);
                     }});
    }
}

void Shell::handleRows(const Table::Event& event) {
    switch (event.change) {
    case Table::Change::Menu:
        selectRows();
        contextMenu_.openAtPointer();
        return;
    case Table::Change::Selection:
        selectRows();
        return;
    case Table::Change::Open:
        actions_.emplace_back(FrameEntities{selection_});
        return;
    case Table::Change::Move:
        regroup(event);
        return;
    case Table::Change::Sort:
        return;
    }
}

} // namespace kagami::editor
