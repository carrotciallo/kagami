// SPDX-License-Identifier: Apache-2.0
#include "scene_document.hpp"

#include "entity_fields.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/json.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <iterator>
#include <map>
#include <ranges>
#include <utility>

namespace kagami::editor {
namespace {

using reflect::FieldInfo;
using reflect::FieldKind;
using reflect::TypeInfo;
using reflect::TypeOps;
using runtime::Entity;
using Bytes = std::vector<std::byte>;

constexpr std::string_view kEntities = "entities";
constexpr std::string_view kResources = "resources";
constexpr std::string_view kComponents = "components";
constexpr std::string_view kVersion = "schema_version";

[[nodiscard]] Bytes defaultOf(const TypeOps& type) {
    Bytes bytes(type.info->size); // Schema structs need no more than the alignment of operator new.
    type.construct(bytes.data());
    return bytes;
}

[[nodiscard]] std::span<const std::byte> bytesAt(const void* value, const TypeInfo& type) {
    return {static_cast<const std::byte*>(value), type.size};
}

/// Writes the fields of `value` that differ from `base` into `object`.
void setFields(JsonList& object, const TypeInfo& type, std::span<const std::byte> value,
               std::span<const std::byte> base, const runtime::SceneIds& ids) {
    const JsonList written = split(runtime::writeStructJson(type, value, ids));
    for (const FieldInfo& field : type.fields) {
        if (field.kind != FieldKind::Padding &&
            !std::ranges::equal(value.subspan(field.offset, field.size),
                                base.subspan(field.offset, field.size))) {
            object.set(field.name, spaced(written.find(field.name)->value));
        }
    }
}

/// Sets the struct `type` in `parent`, one of its members per line at `indent`.
void setStruct(JsonList& parent, const TypeOps& type, std::span<const std::byte> value,
               const void* current, std::string_view indent, const runtime::SceneIds& ids) {
    const TypeInfo& info = *type.info;
    const JsonItem* present = parent.find(info.name);
    if (present != nullptr && current != nullptr) {
        JsonList object = split(present->value);
        setFields(object, info, value, bytesAt(current, info), ids);
        parent.set(info.name, join(object));
        return;
    }
    JsonList object;
    setFields(object, info, value, defaultOf(type), ids);
    // Its key with quotes, colon and space, and a comma behind it.
    parent.set(info.name, laidOut(std::move(object), indent, info.name.size() + 5));
}

/// The structs in the object `text` by their index in `types`.
template <std::size_t N>
[[nodiscard]] Result<std::map<std::uint32_t, Bytes>>
readStructs(const std::array<TypeOps, N>& types, std::string_view text,
            const runtime::SceneIds& ids) {
    std::map<std::uint32_t, Bytes> values;
    for (const JsonItem& item : split(text).items) {
        const auto type =
            std::ranges::find(types, item.key, [](const TypeOps& ops) { return ops.info->name; });
        KAGAMI_ASSERT(type != types.end(), "the scene was read with this component or resource");
        Bytes bytes = defaultOf(*type);
        if (auto read = runtime::readStructJson(*type->info, item.value, bytes, ids); !read) {
            return std::unexpected(read.error());
        }
        values.insert_or_assign(static_cast<std::uint32_t>(type - types.begin()), std::move(bytes));
    }
    return values;
}

/// The structs of an entity, or the resources, before and after. None: not there.
struct Step {
    std::optional<std::string> from;
    std::optional<std::string> to;
};

/// Calls `add` with the index and the new bytes of each struct that differs: empty if it is gone.
template <std::size_t N>
[[nodiscard]] Result<void> differences(const std::array<TypeOps, N>& types, const Step& step,
                                       const runtime::SceneIds& ids, const auto& add) {
    const auto from = readStructs(types, step.from.value_or("{}"), ids);
    if (!from) {
        return std::unexpected(from.error());
    }
    const auto to = readStructs(types, step.to.value_or("{}"), ids);
    if (!to) {
        return std::unexpected(to.error());
    }
    for (std::uint32_t type = 0; type < N; ++type) {
        const auto old = from->find(type);
        const auto now = to->find(type);
        const Bytes before = old != from->end() ? old->second : Bytes{};
        const Bytes after = now != to->end() ? now->second : Bytes{};
        if (before != after) {
            add(type, after);
        }
    }
    return {};
}

[[nodiscard]] std::string structsOf(std::uint64_t id, const JsonItem& item) {
    if (id == 0) {
        return item.value;
    }
    const JsonList entity = split(item.value);
    const JsonItem* components = entity.find(kComponents);
    return components != nullptr ? components->value : "{}";
}

/// Adds what a step changes, unless it removes the entity `id`, to the edit. 0: the resources.
[[nodiscard]] Result<void> addDifferences(runtime::EditScene& edit, std::uint64_t id,
                                          const Step& step, const runtime::SceneIds& ids) {
    if (id == 0) {
        return differences(
            runtime::kResources, step, ids, [&](std::uint32_t type, const Bytes& value) {
                if (!runtime::derivedResource(type)) {
                    edit.resources.push_back(
                        {.resource = type,
                         .value = value.empty() ? defaultOf(runtime::kResources[type]) : value});
                }
            });
    }
    if (!step.to) {
        return {};
    }
    const Entity entity = ids.entities.at(id);
    return differences(
        runtime::kComponents, step, ids, [&](std::uint32_t type, const Bytes& value) {
            if (!runtime::derivedComponent(type)) {
                edit.components.push_back({.entity = entity, .component = type, .value = value});
            }
        });
}

/// Puts the components of other entities that name a removed one into the edit, naming none.
void forget(const runtime::Registry& world, runtime::EditScene& edit) {
    const auto removed = [&](Entity entity) { return std::ranges::contains(edit.removed, entity); };
    const auto place = [&](Entity entity, std::uint32_t id) {
        return std::ranges::find_if(edit.components, [&](const runtime::ComponentEdit& component) {
            return component.entity == entity && component.component == id;
        });
    };
    for (runtime::ComponentEdit& component : edit.components) {
        if (!component.value.empty()) {
            (void)clearEntities(*runtime::kComponents[component.component].info, component.value,
                                removed);
        }
    }
    for (const Entity entity : world.entities()) {
        for (std::uint32_t id = 0; id < runtime::kComponentCount && !removed(entity); ++id) {
            const TypeInfo& type = *runtime::kComponents[id].info;
            const void* current = world.component(entity, id);
            if (current == nullptr || place(entity, id) != edit.components.end() ||
                std::ranges::none_of(type.fields, [](const FieldInfo& field) {
                    return field.kind == FieldKind::Entity;
                })) {
                continue;
            }
            const auto bytes = bytesAt(current, type);
            Bytes value(bytes.begin(), bytes.end());
            if (clearEntities(type, value, removed)) {
                edit.components.push_back(
                    {.entity = entity, .component = id, .value = std::move(value)});
            }
        }
    }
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

Result<SceneDocument> SceneDocument::open(std::string text) {
    auto scene = runtime::parseSceneJson(text);
    if (!scene) {
        return std::unexpected(scene.error());
    }
    const auto current = upToDate(text, *scene);
    if (!current) {
        return std::unexpected(current.error());
    }
    return SceneDocument(std::move(text), *current, std::move(*scene));
}

SceneDocument::SceneDocument(std::string original, std::string_view current,
                             runtime::Registry scene)
    : original_(std::move(original)), scene_(std::move(scene)) {
    const std::size_t begin = current.find_first_of('{');
    const std::size_t end = current.find_last_of('}') + 1;
    head_ = current.substr(0, begin);
    tail_ = current.substr(end);
    root_ = split(current.substr(begin, end - begin));
    entities_ = split(std::exchange(root_.find(kEntities)->value, {}));
    // The reader creates the entities in the order of the file.
    for (const auto [item, entity] : std::views::zip(entities_.items, scene_.entities())) {
        const JsonList members = split(item.value);
        const auto doc = json::read(members.find("id")->value);
        KAGAMI_ASSERT(doc.has_value(), "the scene was read with this id");
        const std::uint64_t id = yyjson_get_uint(yyjson_doc_get_root(doc->get()));
        order_.push_back(id);
        ids_.add(id, entity);
        nextId_ = std::max(nextId_, id + 1);
    }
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
                                             std::span<const runtime::ComponentEdit> edits) const {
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
                      indent, ids_);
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
                                             std::span<const runtime::ComponentEdit> edits) const {
    // Spaced like the entity before it.
    const std::string before = entities_.items.empty() ? "\n    " : entities_.items.back().before;
    const std::string indent = indentOf(before).value_or("");
    JsonList components{.end = '\n' + indent + "  "};
    for (const runtime::ComponentEdit& edit : edits) {
        if (!edit.value.empty()) {
            setStruct(components, runtime::kComponents[edit.component], edit.value, nullptr,
                      indent + "    ", ids_);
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
    Change change;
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

void SceneDocument::replace(std::uint64_t id, const std::optional<Placed>& from,
                            const std::optional<Placed>& to) {
    std::vector<JsonItem>& items = id == 0 ? root_.items : entities_.items;
    const auto at = [](auto& list, const Placed& place) {
        return list.begin() + static_cast<std::ptrdiff_t>(place.index);
    };
    if (from && to) {
        *at(items, *to) = to->item;
        return;
    }
    if (from) {
        items.erase(at(items, *from));
        if (id != 0) {
            order_.erase(at(order_, *from));
        }
    } else if (to) {
        items.insert(at(items, *to), to->item);
        if (id != 0) {
            order_.insert(at(order_, *to), id);
        }
    }
}

void SceneDocument::take(std::span<const Change> changes) {
    for (const Change& change : changes) {
        replace(change.id, change.before, change.after);
    }
}

void SceneDocument::takeBack(std::span<const Change> changes) {
    for (const Change& change : changes | std::views::reverse) {
        replace(change.id, change.after, change.before);
    }
}

Result<void> SceneDocument::follow(runtime::World& world, std::span<const Change> changes,
                                   bool back) {
    // An edit may change an entity more than once: from its first state to its last.
    std::map<std::uint64_t, Step> steps;
    for (const Change& change : changes) {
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
    for (auto& [id, step] : steps) {
        if (back) {
            std::swap(step.from, step.to);
        }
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
    return world.apply(edit).transform([&](const runtime::CommandResult&) {
        for (const std::uint64_t id : removed) {
            ids.remove(id);
        }
        ids_ = std::move(ids);
    });
}

Result<void> SceneDocument::apply(runtime::World& world, const EditInfo& info,
                                  const runtime::EditScene& edit) {
    runtime::EditScene whole = edit;
    if (!whole.removed.empty()) {
        forget(world.registry(), whole);
    }
    const runtime::SceneIds ids = ids_;
    std::map<std::uint64_t, std::vector<runtime::ComponentEdit>> byId;
    for (std::uint32_t i = 0; i < whole.created; ++i) {
        ids_.add(nextId_ + i, world.registry().upcoming(i));
        byId[nextId_ + i] = {};
    }
    const auto refuse = [&](Error error) -> Result<void> {
        ids_ = ids;
        return std::unexpected(std::move(error));
    };
    const Error unknown{.code = ErrorCode::NotFound, .message = "no entity with that id"};
    for (runtime::ComponentEdit& component : whole.components) {
        const auto id = ids_.ids.find(component.entity.packed());
        if (id == ids_.ids.end()) {
            return refuse(unknown);
        }
        byId[id->second].push_back(std::move(component));
    }
    std::vector<std::uint64_t> removed;
    for (const Entity entity : whole.removed) {
        const auto id = ids_.ids.find(entity.packed());
        if (id == ids_.ids.end() || std::ranges::contains(removed, id->second)) {
            return refuse(unknown);
        }
        removed.push_back(id->second);
    }

    std::vector<Change> changes;
    if (!whole.resources.empty()) {
        changes.push_back(changedResources(world.registry(), whole.resources));
    }
    std::size_t end = order_.size();
    for (const auto& [id, components] : byId) {
        if (!std::ranges::contains(removed, id)) {
            changes.push_back(id >= nextId_ ? created(id, end++, components)
                                            : changed(world.registry(), id, components));
        }
    }
    ids_ = ids; // follow() adds the new ones itself.
    // From the last one on, so that the places of the others hold.
    std::ranges::sort(removed, std::greater{}, [this](std::uint64_t id) { return indexOf(id); });
    for (const std::uint64_t id : removed) {
        changes.push_back(
            {.id = id,
             .before = Placed{.index = indexOf(id), .item = entities_.items[indexOf(id)]}});
    }
    if (std::ranges::all_of(changes, [](const Change& change) {
            return change.before && change.after && change.before->item == change.after->item;
        })) {
        return {};
    }
    if (auto followed = follow(world, changes, false); !followed) {
        return followed;
    }
    nextId_ += whole.created;
    take(changes);
    remember(info, std::move(changes));
    return {};
}

void SceneDocument::remember(const EditInfo& info, std::vector<Change> changes) {
    if (saved_ && *saved_ > done_) {
        saved_.reset(); // The edits that led to it can not be made again.
    }
    history_.resize(done_);
    if (info.group == 0 || done_ == 0 || history_.back().info.group != info.group ||
        saved_ == done_) {
        history_.push_back({.info = info, .changes = std::move(changes)});
        ++done_;
        return;
    }
    std::vector<Change>& last = history_.back().changes;
    for (Change& change : changes) {
        const auto same = std::ranges::find(last, change.id, &Change::id);
        if (same != last.end() && same->after && change.before && change.after &&
            same->after->index == change.after->index) {
            same->after = std::move(change.after);
        } else {
            last.push_back(std::move(change));
        }
    }
}

Result<void> SceneDocument::undo(runtime::World& world) {
    const std::vector<Change>& changes = history_[done_ - 1].changes;
    return follow(world, changes, true).transform([&] {
        takeBack(changes);
        --done_;
    });
}

Result<void> SceneDocument::redo(runtime::World& world) {
    const std::vector<Change>& changes = history_[done_].changes;
    return follow(world, changes, false).transform([&] {
        take(changes);
        ++done_;
    });
}

} // namespace kagami::editor
