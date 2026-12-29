// SPDX-License-Identifier: Apache-2.0
#include "scene_document.hpp"

#include "prefab_edits.hpp"
#include "scene_structs.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/json.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <format>
#include <iterator>
#include <map>
#include <ranges>
#include <utility>

namespace kagami::editor {
namespace {

using reflect::TypeOps;
using runtime::Entity;

constexpr std::string_view kEntities = "entities";
constexpr std::string_view kResources = "resources";
constexpr std::string_view kComponents = "components";
constexpr std::string_view kVersion = "schema_version";
constexpr std::string_view kGroups = "groups";
constexpr std::string_view kPrefabs = "prefabs";

[[nodiscard]] std::string structsOf(std::uint64_t id, const JsonItem& item) {
    if (id == 0) {
        return item.value;
    }
    const JsonList entity = split(item.value);
    const JsonItem* components = entity.find(kComponents);
    return components != nullptr ? components->value : "{}";
}

[[nodiscard]] std::uint64_t idOf(const JsonItem& item) {
    const JsonList members = split(item.value);
    const auto doc = json::read(members.find("id")->value);
    KAGAMI_ASSERT(doc.has_value(), "the scene was read with this id");
    return yyjson_get_uint(yyjson_doc_get_root(doc->get()));
}

/// What of the text of a prefab instance decides about its entities.
[[nodiscard]] std::string bodyOf(const JsonItem& item) {
    JsonList members = split(item.value);
    members.erase("name");
    members.erase("group");
    return join(members);
}

/// `text` with the current schema version. All that a person wrote stays if only the version
/// differs; the steps that change more write the file anew.
[[nodiscard]] Result<std::string> upToDate(const std::string& text,
                                           const runtime::Registry& scene) {
    const std::size_t begin = text.find_first_of('{');
    const std::size_t end = text.find_last_of('}') + 1;
    JsonList root = split(std::string_view(text).substr(begin, end - begin));
    const std::string version = std::format("{}", runtime::kSchemaVersion);
    if (root.find(kVersion)->value == version) {
        return text;
    }
    root.set(kVersion, version);
    std::string bumped = text.substr(0, begin) + join(root) + text.substr(end);
    if (const auto read = runtime::parseSceneJson(bumped);
        read && runtime::writeCookedScene(*read) == runtime::writeCookedScene(scene)) {
        return bumped;
    }
    return runtime::migrateSceneJson(text);
}

} // namespace

Result<SceneDocument> SceneDocument::open(std::string text, runtime::PrefabResolver prefabs) {
    auto scene = runtime::parseSceneJson(text);
    if (!scene) {
        return std::unexpected(scene.error());
    }
    const auto current = upToDate(text, *scene);
    if (!current) {
        return std::unexpected(current.error());
    }
    std::vector<runtime::ExpandedPrefab> expanded;
    if (prefabs) {
        auto whole = runtime::parseSceneJson(text, prefabs, &expanded);
        if (!whole) {
            return std::unexpected(whole.error());
        }
        *scene = std::move(*whole);
    }
    SceneDocument document(std::move(text), *current, std::move(*scene), std::move(prefabs));
    for (runtime::ExpandedPrefab& each : expanded) {
        document.instances_.emplace(each.instance, Instance{.entities = std::move(each.entities),
                                                            .paths = std::move(each.paths),
                                                            .members = std::move(each.members)});
    }
    document.readBodies();
    return document;
}

SceneDocument::SceneDocument(std::string original, std::string_view current,
                             runtime::Registry scene, runtime::PrefabResolver prefabs)
    : original_(std::move(original)), prefabs_(std::move(prefabs)), scene_(std::move(scene)) {
    const std::size_t begin = current.find_first_of('{');
    const std::size_t end = current.find_last_of('}') + 1;
    head_ = current.substr(0, begin);
    tail_ = current.substr(end);
    root_ = split(current.substr(begin, end - begin));
    entities_ = split(std::exchange(root_.find(kEntities)->value, {}));
    // The reader creates the entities in the order of the file, and those of instances behind them.
    for (const auto [item, entity] : std::views::zip(entities_.items, scene_.entities())) {
        const std::uint64_t id = idOf(item);
        order_.push_back(id);
        ids_.add(id, entity);
        nextId_ = std::max(nextId_, id + 1);
    }
    readMetadata();
}

void SceneDocument::readMetadata() {
    JsonList root{.open = '{', .items = {}, .end = {}};
    root.set(kVersion, root_.find(kVersion)->value);
    for (const std::string_view key : {kGroups, kPrefabs}) {
        if (const JsonItem* present = root_.find(key); present != nullptr) {
            root.set(key, present->value);
        }
    }
    auto read = runtime::parseSceneMetadata(join(root));
    KAGAMI_ASSERT(read.has_value(), "every text here has been read as a whole");
    metadata_ = std::move(*read);
}

void SceneDocument::readBodies() {
    if (const JsonItem* list = root_.find(kPrefabs); list != nullptr) {
        for (const JsonItem& item : split(list->value).items) {
            if (const auto found = instances_.find(idOf(item)); found != instances_.end()) {
                found->second.body = bodyOf(item);
            }
        }
    }
}

std::optional<SceneDocument::Member> SceneDocument::memberOf(Entity entity) const {
    for (const auto& [id, instance] : instances_) {
        if (std::ranges::contains(instance.entities, entity)) {
            const auto member = instance.members.ids.find(entity.packed());
            return Member{.instance = id,
                          .id = member != instance.members.ids.end() ? member->second : 0};
        }
    }
    return std::nullopt;
}

std::span<const Entity> SceneDocument::entitiesOf(std::uint64_t instance) const {
    const auto found = instances_.find(instance);
    return found == instances_.end() ? std::span<const Entity>{} : found->second.entities;
}

std::string SceneDocument::text() const {
    if (done_ == 0) {
        return original_;
    }
    JsonList root = root_;
    root.find(kEntities)->value = join(entities_);
    return head_ + join(root) + tail_;
}

void SceneDocument::setSaved() {
    saved_ = done_;
}

std::size_t SceneDocument::indexOf(std::uint64_t id) const {
    return static_cast<std::size_t>(std::ranges::find(order_, id) - order_.begin());
}

SceneDocument::Change SceneDocument::changed(const runtime::Registry& world, std::uint64_t id,
                                             std::span<const runtime::ComponentEdit> edits,
                                             const runtime::SceneIds& ids) const {
    const Placed before{.index = indexOf(id), .item = entities_.items[indexOf(id)]};
    JsonList entity = split(before.item.value);
    const JsonItem* present = entity.find(kComponents);
    JsonList components = split(present != nullptr ? std::string_view(present->value) : "{}");
    const std::string indent =
        components.items.empty() ? "" : indentOf(components.items.back().before).value_or("");
    for (const runtime::ComponentEdit& edit : edits) {
        const TypeOps& type = runtime::kComponents[edit.component];
        if (edit.value.empty()) {
            components.erase(type.info->name);
        } else {
            setStruct(components, type, edit.value, world.component(edit.entity, edit.component),
                      indent, ids);
        }
    }
    if (present != nullptr || !components.items.empty()) {
        entity.set(kComponents, join(components));
    }
    Placed after = before;
    after.item.value = join(entity);
    return {.id = id, .before = before, .after = std::move(after)};
}

SceneDocument::Change SceneDocument::created(std::uint64_t id, std::size_t index,
                                             std::span<const runtime::ComponentEdit> edits,
                                             const runtime::SceneIds& ids) const {
    // Spaced like the entity before it.
    const std::string before = entities_.items.empty() ? "\n    " : entities_.items.back().before;
    const std::string indent = indentOf(before).value_or("");
    JsonList components{.end = '\n' + indent + "  "};
    for (const runtime::ComponentEdit& edit : edits) {
        if (!edit.value.empty()) {
            setStruct(components, runtime::kComponents[edit.component], edit.value, nullptr,
                      indent + "    ", ids);
        }
    }
    for (JsonItem& item : components.items) {
        item.before = '\n' + indent + "    ";
    }
    JsonList entity{.end = '\n' + indent};
    entity.set("id", std::format("{}", id));
    entity.set(kComponents, components.items.empty() ? "{}" : join(components));
    for (JsonItem& item : entity.items) {
        item.before = '\n' + indent + "  ";
    }
    return {.id = id,
            .after = Placed{.index = index, .item = {.before = before, .value = join(entity)}}};
}

SceneDocument::Change
SceneDocument::changedResources(const runtime::Registry& world,
                                std::span<const runtime::ResourceEdit> edits) const {
    Change change{.key = std::string(kResources)};
    JsonList resources;
    JsonItem item{.before = "\n  ", .key = std::string(kResources), .colon = ": "};
    std::size_t index = 1; // Behind the version.
    if (const JsonItem* present = root_.find(kResources); present != nullptr) {
        index = static_cast<std::size_t>(present - root_.items.data());
        change.before = Placed{.index = index, .item = *present};
        item = *present;
        resources = split(item.value);
    } else {
        item.before = root_.items.front().before;
    }
    const std::string indent =
        resources.items.empty() ? "" : indentOf(resources.items.back().before).value_or("");
    for (const runtime::ResourceEdit& edit : edits) {
        setStruct(resources, runtime::kResources[edit.resource], edit.value,
                  world.resource(edit.resource), indent, ids_);
    }
    item.value = join(resources);
    change.after = Placed{.index = index, .item = std::move(item)};
    return change;
}

void SceneDocument::replace(const Change& change, const std::optional<Placed>& from,
                            const std::optional<Placed>& to) {
    std::vector<JsonItem>& items = change.id == 0 ? root_.items : entities_.items;
    const auto at = [](auto& list, const Placed& place) {
        return list.begin() + static_cast<std::ptrdiff_t>(place.index);
    };
    if (from && to) {
        *at(items, *to) = to->item;
        return;
    }
    if (from) {
        items.erase(at(items, *from));
        if (change.id != 0) {
            order_.erase(at(order_, *from));
        }
    } else if (to) {
        items.insert(at(items, *to), to->item);
        if (change.id != 0) {
            order_.insert(at(order_, *to), change.id);
        }
    }
}

void SceneDocument::take(std::span<const Change> changes) {
    for (const Change& change : changes) {
        replace(change, change.before, change.after);
    }
    readMetadata();
}

void SceneDocument::takeBack(std::span<const Change> changes) {
    for (const Change& change : changes | std::views::reverse) {
        replace(change, change.after, change.before);
    }
    readMetadata();
}

std::vector<SceneDocument::Change> SceneDocument::metadataChanges(std::string_view text) const {
    const std::size_t begin = text.find_first_of('{');
    const JsonList root = split(text.substr(begin, text.find_last_of('}') + 1 - begin));
    std::vector<Change> changes;
    std::size_t end = root_.items.size();
    for (const std::string_view key : {kGroups, kPrefabs}) {
        const JsonItem* now = root.find(key);
        const JsonItem* old = root_.find(key);
        if (now == nullptr || (old != nullptr && *old == *now)) {
            continue; // prefab_edits.hpp leaves an empty array.
        }
        const std::size_t index =
            old != nullptr ? static_cast<std::size_t>(old - root_.items.data()) : end++;
        Change& change = changes.emplace_back(Change{.key = std::string(key)});
        if (old != nullptr) {
            change.before = Placed{.index = index, .item = *old};
        }
        change.after = Placed{.index = index, .item = *now};
    }
    return changes;
}

Result<SceneDocument::Instance> SceneDocument::expand(const runtime::Registry& world,
                                                      const Instance* old, std::string body,
                                                      runtime::EditScene& edit) const {
    std::vector<runtime::ExpandedPrefab> expanded;
    const auto alone = runtime::parseSceneJson(
        std::format(R"({{"schema_version": {}, "entities": [], "prefabs": [{}]}})",
                    runtime::kSchemaVersion, body),
        prefabs_, &expanded);
    if (!alone) {
        return std::unexpected(alone.error());
    }
    const std::vector<Entity>& from = expanded.front().entities;
    Instance made{.body = std::move(body)};
    // A member of the prefab stays the same entity, wherever it stands in the source.
    std::map<runtime::MemberPath, Entity> left;
    if (old != nullptr) {
        for (const auto [path, entity] : std::views::zip(old->paths, old->entities)) {
            left.emplace(path, entity);
        }
    }
    made.paths = std::move(expanded.front().paths);
    made.entities.reserve(from.size());
    for (const runtime::MemberPath& path : made.paths) {
        const auto same = left.extract(path);
        made.entities.push_back(same ? same.mapped() : world.upcoming(edit.created++));
    }
    std::ranges::copy(left | std::views::values, std::back_inserter(edit.removed));
    std::map<std::uint64_t, Entity> names;
    for (const auto [source, target] : std::views::zip(from, made.entities)) {
        names.emplace(source.packed(), target);
    }
    for (const auto [source, target] : std::views::zip(from, made.entities)) {
        addDifferences(edit, world, target, *alone, source, names);
    }
    for (const auto& [member, entity] : expanded.front().members.entities) {
        made.members.add(member, names.at(entity.packed()));
    }
    return made;
}

Result<SceneDocument::Instances> SceneDocument::expandAll(const runtime::Registry& world,
                                                          std::string_view prefabs,
                                                          runtime::EditScene& edit) const {
    Instances result;
    if (!prefabs_) {
        return result;
    }
    for (const JsonItem& item : split(prefabs).items) {
        const std::uint64_t id = idOf(item);
        std::string body = bodyOf(item);
        const auto old = instances_.find(id);
        if (old != instances_.end() && old->second.body == body) {
            result.emplace(id, old->second);
            continue;
        }
        auto made =
            expand(world, old != instances_.end() ? &old->second : nullptr, std::move(body), edit);
        if (!made) {
            return std::unexpected(made.error());
        }
        result.emplace(id, std::move(*made));
    }
    for (const auto& [id, instance] : instances_) {
        if (!result.contains(id)) {
            edit.removed.insert(edit.removed.end(), instance.entities.begin(),
                                instance.entities.end());
        }
    }
    return result;
}

std::string SceneDocument::prefabsAfter(std::span<const Change> changes, bool back) const {
    const JsonItem* now = root_.find(kPrefabs);
    std::string text = now != nullptr ? now->value : "[]";
    const auto of = [](const Change& change) { return change.id == 0 && change.key == kPrefabs; };
    const auto takeText = [&](const std::optional<Placed>& to) {
        text = to ? to->item.value : "[]";
    };
    if (back) {
        if (const auto first = std::ranges::find_if(changes, of); first != changes.end()) {
            takeText(first->before);
        }
        return text;
    }
    for (const Change& change : changes | std::views::filter(of)) {
        takeText(change.after);
    }
    return text;
}

Result<void> SceneDocument::follow(runtime::World& world, std::span<const Change> changes,
                                   bool back) {
    // An edit may change an entity more than once: from its first state to its last.
    std::map<std::uint64_t, Step> steps;
    for (const Change& change : changes) {
        if (change.id == 0 && change.key != kResources) {
            continue;
        }
        const auto [step, first] = steps.try_emplace(
            change.id,
            Step{.from = change.before ? std::optional(structsOf(change.id, change.before->item))
                                       : std::nullopt});
        step->second.to =
            change.after ? std::optional(structsOf(change.id, change.after->item)) : std::nullopt;
    }
    runtime::EditScene edit;
    runtime::SceneIds ids = ids_;
    std::vector<std::uint64_t> removed;
    if (back) {
        for (Step& step : steps | std::views::values) {
            std::swap(step.from, step.to);
        }
    }
    for (const auto& [id, step] : steps) {
        if (id != 0 && !step.from && step.to) {
            ids.add(id, world.registry().upcoming(edit.created++));
        } else if (id != 0 && step.from && !step.to) {
            edit.removed.push_back(ids.entities.at(id));
            removed.push_back(id);
        }
    }
    for (const auto& [id, step] : steps) {
        if (auto read = addDifferences(edit, id, step, ids); !read) {
            return read;
        }
    }
    auto instances = expandAll(world.registry(), prefabsAfter(changes, back), edit);
    if (!instances) {
        return std::unexpected(instances.error());
    }
    return world.apply(edit).transform([&](const runtime::CommandResult&) {
        for (const std::uint64_t id : removed) {
            ids.remove(id);
        }
        ids_ = std::move(ids);
        instances_ = std::move(*instances);
    });
}

Result<std::string> SceneDocument::planInstances(const runtime::Registry& world,
                                                 runtime::EditScene& edit) const {
    Result<std::string> next = text();
    std::map<std::uint64_t, std::vector<Entity>> removed;
    std::erase_if(edit.removed, [&](Entity entity) {
        const auto member = memberOf(entity);
        if (member) {
            removed[member->instance].push_back(entity);
        }
        return member.has_value();
    });
    for (const auto& [instance, entities] : removed) {
        if (entities.size() != entitiesOf(instance).size()) {
            return makeError(ErrorCode::Unsupported,
                             "a part of a prefab instance can only be deleted in its prefab");
        }
        next = next.and_then(
            [&](const std::string& now) { return removePrefabInstance(now, instance); });
    }
    for (const Entity entity : edit.removed) {
        const auto id = ids_.ids.find(entity.packed());
        if (id != ids_.ids.end()) {
            next = next.and_then(
                [&](const std::string& now) { return setEntityGroup(now, id->second, 0); });
        }
    }
    std::vector<runtime::ComponentEdit> rest;
    for (runtime::ComponentEdit& component : edit.components) {
        const auto member = memberOf(component.entity);
        if (!member) {
            rest.push_back(std::move(component));
            continue;
        }
        if (removed.contains(member->instance)) {
            continue;
        }
        if (member->id == 0) {
            return makeError(ErrorCode::Unsupported,
                             "this belongs to a prefab within the prefab: change it there");
        }
        const TypeOps& type = runtime::kComponents[component.component];
        const auto& instance =
            *std::ranges::find(metadata_.prefabs, member->instance, &runtime::PrefabInstance::id);
        const auto overrides = instance.overridesJson.find(member->id);
        const JsonList present =
            overrides != instance.overridesJson.end() ? split(overrides->second) : JsonList{};
        const auto value = component.value.empty()
                               ? Result<std::string>("null")
                               : overrideOf(instance, type, component.value,
                                            world.component(component.entity, component.component),
                                            present.find(type.info->name),
                                            instances_.at(member->instance).members);
        if (!value) {
            return value;
        }
        next = next.and_then([&](const std::string& now) {
            return setPrefabOverride(now, member->instance, member->id, type.info->name, *value);
        });
    }
    edit.components = std::move(rest);
    return next;
}

Result<SceneDocument::Plan> SceneDocument::plan(const runtime::Registry& world,
                                                runtime::EditScene edit,
                                                std::span<const Entity> made) const {
    if (!edit.removed.empty()) {
        forget(world, edit);
    }
    const bool instances =
        std::ranges::any_of(edit.components, [&](const runtime::ComponentEdit& component) {
            return memberOf(component.entity).has_value();
        });
    Plan plan{.nextId = nextId_ + made.size()};
    if (instances ||
        (!edit.removed.empty() && !(metadata_.groups.empty() && metadata_.prefabs.empty()))) {
        const auto next = planInstances(world, edit);
        if (!next) {
            return std::unexpected(next.error());
        }
        plan.changes = metadataChanges(*next);
    }

    runtime::SceneIds ids = ids_;
    std::map<std::uint64_t, std::vector<runtime::ComponentEdit>> byId;
    for (std::size_t i = 0; i < made.size(); ++i) {
        ids.add(nextId_ + i, made[i]);
        byId[nextId_ + i] = {};
    }
    const Error unknown{.code = ErrorCode::NotFound, .message = "no entity with that id"};
    for (runtime::ComponentEdit& component : edit.components) {
        const auto id = ids.ids.find(component.entity.packed());
        if (id == ids.ids.end()) {
            return std::unexpected(unknown);
        }
        byId[id->second].push_back(std::move(component));
    }
    std::vector<std::uint64_t> removed;
    for (const Entity entity : edit.removed) {
        const auto id = ids.ids.find(entity.packed());
        if (id == ids.ids.end() || std::ranges::contains(removed, id->second)) {
            return std::unexpected(unknown);
        }
        removed.push_back(id->second);
    }
    if (!edit.resources.empty()) {
        // Behind the groups and prefabs: it may be a new member that moves them.
        plan.changes.push_back(changedResources(world, edit.resources));
    }
    std::size_t end = order_.size();
    for (const auto& [id, components] : byId) {
        if (!std::ranges::contains(removed, id)) {
            plan.changes.push_back(id >= nextId_ ? created(id, end++, components, ids)
                                                 : changed(world, id, components, ids));
        }
    }
    // From the last one on, so that the places of the others hold.
    std::ranges::sort(removed, std::greater{}, [this](std::uint64_t id) { return indexOf(id); });
    for (const std::uint64_t id : removed) {
        plan.changes.push_back(
            {.id = id,
             .before = Placed{.index = indexOf(id), .item = entities_.items[indexOf(id)]}});
    }
    if (std::ranges::all_of(plan.changes, [](const Change& change) {
            return change.before && change.after && change.before->item == change.after->item;
        })) {
        plan.changes.clear();
    }
    return plan;
}

Result<void> SceneDocument::apply(runtime::World& world, const EditInfo& info,
                                  const runtime::EditScene& edit) {
    std::vector<Entity> made;
    made.reserve(edit.created);
    for (std::uint32_t i = 0; i < edit.created; ++i) {
        made.push_back(world.registry().upcoming(i));
    }
    auto planned = plan(world.registry(), edit, made);
    if (!planned) {
        return std::unexpected(planned.error());
    }
    if (planned->changes.empty()) {
        return {};
    }
    if (auto followed = follow(world, planned->changes, false); !followed) {
        return followed;
    }
    nextId_ = planned->nextId;
    take(planned->changes);
    remember(info, std::move(planned->changes));
    return {};
}

Result<void> SceneDocument::adopt(const runtime::Registry& before, const runtime::Registry& after,
                                  const EditInfo& info) {
    runtime::EditScene edit = differences(before, after);
    std::vector<Entity> made;
    std::ranges::copy_if(after.entities(), std::back_inserter(made),
                         [&](Entity entity) { return !before.alive(entity); });
    const std::vector<Entity> removed = edit.removed;
    auto planned = plan(before, std::move(edit), made);
    if (!planned) {
        return std::unexpected(planned.error());
    }
    if (planned->changes.empty()) {
        return {};
    }
    take(planned->changes);
    for (const Entity entity : removed) {
        if (const auto id = ids_.ids.find(entity.packed()); id != ids_.ids.end()) {
            ids_.remove(id->second);
        }
    }
    for (std::size_t i = 0; i < made.size(); ++i) {
        ids_.add(nextId_ + i, made[i]);
    }
    nextId_ = planned->nextId;
    // The world shows the instances as the agent left them already.
    std::erase_if(instances_, [&](const auto& instance) {
        return !std::ranges::contains(metadata_.prefabs, instance.first,
                                      &runtime::PrefabInstance::id);
    });
    readBodies();
    remember(info, std::move(planned->changes));
    return {};
}

Result<void> SceneDocument::applyText(runtime::World& world, const EditInfo& info,
                                      std::string_view text) {
    std::vector<Change> changes = metadataChanges(text);
    if (changes.empty()) {
        return {};
    }
    if (auto followed = follow(world, changes, false); !followed) {
        return followed;
    }
    take(changes);
    remember(info, std::move(changes));
    return {};
}

Result<void> SceneDocument::applyWithSource(runtime::World& world, const EditInfo& info,
                                            std::string_view text, SourceEdit source) {
    std::vector<Change> changes = metadataChanges(text);
    if (auto followed = followSource(world, changes, source, false); !followed) {
        return followed;
    }
    take(changes);
    remember(info, std::move(changes));
    history_.back().source = std::move(source);
    return {};
}

Result<void> SceneDocument::followAnew(runtime::World& world, std::span<const Change> changes,
                                       bool back) {
    const Instances before = instances_;
    for (Instance& instance : instances_ | std::views::values) {
        instance.body.clear();
    }
    auto followed = follow(world, changes, back);
    if (!followed) {
        instances_ = before;
    }
    return followed;
}

Result<void> SceneDocument::followSource(runtime::World& world, std::span<const Change> changes,
                                         const SourceEdit& source, bool back) {
    const std::string& to = back ? source.before : source.after;
    // The world takes the new source, with every instance of it, before the file does.
    const runtime::PrefabResolver files = prefabs_;
    prefabs_ = [&](const Guid& guid) {
        return guid == source.prefab ? Result<std::string>(to) : files(guid);
    };
    auto followed = followAnew(world, changes, back);
    prefabs_ = files;
    if (!followed) {
        return followed;
    }
    return platform::writeFileAtomic(source.file, std::as_bytes(std::span(to)),
                                     platform::Durability::Disk)
        .or_else([&](const Error& failed) -> Result<void> {
            if (const auto returned = followAnew(world, changes, !back); !returned) {
                logError("editor: {}", returned.error().message);
            }
            return std::unexpected(failed);
        });
}

bool SceneDocument::sourceIs(const SourceEdit& source, std::string_view text) const {
    const auto now = prefabs_(source.prefab);
    return now && *now == text;
}

Result<void> SceneDocument::refreshPrefabs(runtime::World& world) {
    return followAnew(world, {}, false);
}

void SceneDocument::remember(const EditInfo& info, std::vector<Change> changes) {
    if (saved_ && *saved_ > done_) {
        saved_.reset(); // The edits that led to it can not be made again.
    }
    history_.resize(done_);
    if (info.group == 0 || done_ == 0 || history_.back().info.group != info.group ||
        saved_ == done_) {
        history_.push_back({.info = info, .changes = std::move(changes), .source = {}});
        ++done_;
        return;
    }
    std::vector<Change>& last = history_.back().changes;
    for (Change& change : changes) {
        const auto same = std::ranges::find_if(last, [&](const Change& other) {
            return other.id == change.id && other.key == change.key;
        });
        if (same != last.end() && same->after && change.before && change.after &&
            same->after->index == change.after->index) {
            same->after = std::move(change.after);
        } else {
            last.push_back(std::move(change));
        }
    }
}

Result<void> SceneDocument::undo(runtime::World& world) {
    const Edit& edit = history_[done_ - 1];
    const bool whole = edit.source && sourceIs(*edit.source, edit.source->after);
    if (edit.source && !whole) {
        // The work of another program stays, and the scene gets its own part back.
        logWarn("editor: {} has changed since and stays as it is", edit.source->file.string());
    }
    return (whole ? followSource(world, edit.changes, *edit.source, true)
                  : follow(world, edit.changes, true))
        .transform([&] {
            takeBack(edit.changes);
            --done_;
        });
}

Result<void> SceneDocument::redo(runtime::World& world) {
    const Edit& edit = history_[done_];
    if (edit.source && !sourceIs(*edit.source, edit.source->before)) {
        // Without its values in the source, the scene would lose them.
        return makeError(ErrorCode::InvalidArgument,
                         edit.source->file.string() + " has changed since");
    }
    return (edit.source ? followSource(world, edit.changes, *edit.source, false)
                        : follow(world, edit.changes, false))
        .transform([&] {
            take(edit.changes);
            ++done_;
        });
}

} // namespace kagami::editor
