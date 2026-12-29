// SPDX-License-Identifier: Apache-2.0
#include "scene_structs.hpp"

#include "entity_fields.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <map>

namespace kagami::editor {
namespace {

using reflect::FieldInfo;
using reflect::FieldKind;
using reflect::TypeInfo;
using reflect::TypeOps;
using runtime::Entity;

[[nodiscard]] Bytes defaultOf(const TypeOps& type) {
    Bytes bytes(type.info->size); // Schema structs need no more than the alignment of operator new.
    type.construct(bytes.data());
    return bytes;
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

[[nodiscard]] bool same(const void* a, const void* b, const TypeInfo& type) {
    return a == b ||
           (a != nullptr && b != nullptr && std::ranges::equal(bytesAt(a, type), bytesAt(b, type)));
}

} // namespace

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

Result<void> addDifferences(runtime::EditScene& edit, std::uint64_t id, const Step& step,
                            const runtime::SceneIds& ids) {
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

Result<std::string> overrideOf(const runtime::PrefabInstance& instance, const TypeOps& type,
                               std::span<const std::byte> value, const void* current,
                               const JsonItem* present, const runtime::SceneIds& members) {
    const TypeInfo& info = *type.info;
    const Bytes defaults = defaultOf(type);
    const auto base =
        current != nullptr ? bytesAt(current, info) : std::span<const std::byte>(defaults);
    Bytes local(value.begin(), value.end());
    if (type.info == runtime::kComponents[runtime::kComponentId<runtime::Transform>].info) {
        runtime::Transform transform;
        std::memcpy(&transform, local.data(), sizeof(transform));
        const Vec3 scale = instance.scale;
        if (scale.x == 0.0F || scale.y == 0.0F || scale.z == 0.0F) {
            return makeError(ErrorCode::Unsupported,
                             "the prefab instance has no size: give it a scale first");
        }
        const Quat back = conjugate(normalize(instance.rotation));
        const Vec3d away = transform.position - instance.position;
        const Vec3 turned =
            rotate(back, Vec3{static_cast<float>(away.x), static_cast<float>(away.y),
                              static_cast<float>(away.z)});
        transform.position = {static_cast<double>(turned.x / scale.x),
                              static_cast<double>(turned.y / scale.y),
                              static_cast<double>(turned.z / scale.z)};
        transform.rotation = normalize(back * transform.rotation);
        transform.scale = {transform.scale.x / scale.x, transform.scale.y / scale.y,
                           transform.scale.z / scale.z};
        std::memcpy(local.data(), &transform, sizeof(transform));
    } else {
        // World places of other components, which only the prefab itself can set.
        constexpr std::array<std::string_view, 6> kPlaces{"anchorB",   "axisB",     "normalB",
                                                          "boundsMin", "boundsMax", "goal"};
        for (const FieldInfo& field : info.fields) {
            if (std::ranges::contains(kPlaces, field.name) &&
                !std::ranges::equal(value.subspan(field.offset, field.size),
                                    base.subspan(field.offset, field.size))) {
                return makeError(ErrorCode::Unsupported,
                                 std::format("{}.{} is a place in the prefab: change it there",
                                             info.name, field.name));
            }
        }
    }
    const JsonList written = split(runtime::writeStructJson(info, local, members));
    JsonList object =
        present != nullptr && present->value != "null" ? split(present->value) : JsonList{};
    for (const FieldInfo& field : info.fields) {
        if (field.kind != FieldKind::Padding &&
            !std::ranges::equal(value.subspan(field.offset, field.size),
                                base.subspan(field.offset, field.size))) {
            object.set(field.name, spaced(written.find(field.name)->value));
        }
    }
    return join(object);
}

void addDifferences(runtime::EditScene& edit, const runtime::Registry& from, Entity old,
                    const runtime::Registry& to, Entity now,
                    const std::map<std::uint64_t, Entity>& names) {
    for (std::uint32_t id = 0; id < runtime::kComponentCount; ++id) {
        const TypeInfo& type = *runtime::kComponents[id].info;
        const void* before = from.component(old, id);
        const void* after = to.component(now, id);
        if (runtime::derivedComponent(id) || (before == nullptr && after == nullptr)) {
            continue;
        }
        Bytes value;
        if (after != nullptr) {
            const auto stored = bytesAt(after, type);
            value.assign(stored.begin(), stored.end());
            mapEntities(type, value, [&](Entity entity) {
                const auto name = names.find(entity.packed());
                return name != names.end() ? name->second : entity;
            });
        }
        if (after == nullptr || !same(before, value.data(), type)) {
            edit.components.push_back({.entity = old, .component = id, .value = std::move(value)});
        }
    }
}

runtime::EditScene differences(const runtime::Registry& before, const runtime::Registry& after) {
    runtime::EditScene edit;
    std::ranges::copy_if(before.entities(), std::back_inserter(edit.removed),
                         [&](Entity entity) { return !after.alive(entity); });
    for (const Entity entity : after.entities()) {
        edit.created += before.alive(entity) ? 0U : 1U;
        addDifferences(edit, before, entity, after, entity, {});
    }
    for (std::uint32_t id = 0; id < runtime::kResourceCount; ++id) {
        const TypeInfo& type = *runtime::kResources[id].info;
        if (!runtime::derivedResource(id) && !same(before.resource(id), after.resource(id), type)) {
            const auto now = bytesAt(after.resource(id), type);
            edit.resources.push_back({.resource = id, .value = {now.begin(), now.end()}});
        }
    }
    return edit;
}

} // namespace kagami::editor
