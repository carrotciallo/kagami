// SPDX-License-Identifier: Apache-2.0
#include "prefab_edits.hpp"

#include "json_text.hpp"

#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <format>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace kagami::editor {
namespace {

constexpr std::string_view kGroups = "groups";
constexpr std::string_view kPrefabs = "prefabs";
constexpr std::string_view kEntities = "entities";
constexpr std::string_view kOverrides = "overrides";

/// A scene, taken apart down to its outermost members.
struct Parts {
    std::string head;
    JsonList root;
    std::string tail;

    [[nodiscard]] std::string text() const { return head + join(root) + tail; }
    [[nodiscard]] JsonList array(std::string_view key) const {
        const JsonItem* present = root.find(key);
        return present != nullptr ? split(present->value) : JsonList{.open = '['};
    }
    /// The spaces before the outermost members.
    [[nodiscard]] std::string indent() const {
        return root.items.empty() ? "  " : indentOf(root.items.back().before).value_or("  ");
    }
    /// Adds an object to the array `key`, in a line of its own.
    void append(std::string_view key, const JsonList& object) {
        JsonList list = array(key);
        const std::string before =
            list.items.empty() ? '\n' + indent() + "  " : list.items.back().before;
        if (list.items.empty()) {
            list.end = '\n' + indent();
        }
        list.items.push_back({.before = before, .value = join(object)});
        root.set(key, join(list));
    }
};

[[nodiscard]] Result<Parts> partsOf(std::string_view text) {
    const auto doc = json::read(text);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    if (!yyjson_is_obj(yyjson_doc_get_root(doc->get()))) {
        return makeError(ErrorCode::InvalidArgument, "a scene is a JSON object");
    }
    const std::size_t begin = text.find_first_of('{');
    const std::size_t end = text.find_last_of('}') + 1;
    return Parts{.head = std::string(text.substr(0, begin)),
                 .root = split(text.substr(begin, end - begin)),
                 .tail = std::string(text.substr(end))};
}

[[nodiscard]] std::uint64_t numberOf(const JsonItem* item) {
    std::uint64_t value = 0;
    if (item != nullptr) {
        const std::string_view text = item->value;
        std::from_chars(std::to_address(text.begin()), std::to_address(text.end()), value);
    }
    return value;
}

/// Calls `change` with the object that has this id in the array `key` of a scene.
[[nodiscard]] Result<std::string> changeObject(std::string_view scene, std::string_view key,
                                               std::uint64_t id, const auto& change) {
    auto parts = partsOf(scene);
    if (!parts) {
        return std::unexpected(parts.error());
    }
    JsonList list = parts->array(key);
    const auto found = std::ranges::find_if(list.items, [id](const JsonItem& item) {
        return numberOf(split(item.value).find("id")) == id;
    });
    if (found == list.items.end()) {
        return makeError(ErrorCode::NotFound, std::format("{} has no id {}", key, id));
    }
    JsonList object = split(found->value);
    change(object);
    found->value = join(object);
    parts->root.set(key, join(list));
    return parts->text();
}

[[nodiscard]] Result<std::string> removeObject(std::string_view scene, std::string_view key,
                                               std::uint64_t id) {
    auto parts = partsOf(scene);
    if (!parts) {
        return std::unexpected(parts.error());
    }
    JsonList list = parts->array(key);
    if (std::erase_if(list.items, [id](const JsonItem& item) {
            return numberOf(split(item.value).find("id")) == id;
        }) == 0) {
        return makeError(ErrorCode::NotFound, std::format("{} has no id {}", key, id));
    }
    parts->root.set(key, join(list));
    return parts->text();
}

[[nodiscard]] std::uint64_t nextId(const auto& entries) {
    std::uint64_t next = 1;
    for (const auto& entry : entries) {
        next = std::max(next, entry.id + 1);
    }
    return next;
}

[[nodiscard]] Result<void> checkGroup(const runtime::SceneSourceMetadata& scene,
                                      std::uint64_t group) {
    if (group != 0 && !std::ranges::contains(scene.groups, group, &runtime::SceneGroup::id)) {
        return makeError(ErrorCode::NotFound, std::format("no group with id {}", group));
    }
    return {};
}

[[nodiscard]] std::string arrayOf(const std::vector<std::uint64_t>& ids) {
    JsonList list{.open = '['};
    for (const std::uint64_t id : ids) {
        list.items.push_back(
            {.before = list.items.empty() ? "" : " ", .value = std::format("{}", id)});
    }
    return join(list);
}

/// States a member that differs from its default, and none that does not.
void state(JsonList& object, std::string_view key, bool differs, std::string value) {
    if (differs) {
        object.set(key, std::move(value));
    } else {
        object.erase(key);
    }
}

void setPlace(JsonList& object, const Vec3d& position, const Quat& rotation, const Vec3& scale) {
    // The shortest text that reads back as the same number.
    state(object, "position", position != Vec3d{},
          std::format("[{}, {}, {}]", position.x, position.y, position.z));
    state(object, "rotation", rotation != Quat{},
          std::format("[{}, {}, {}, {}]", rotation.x, rotation.y, rotation.z, rotation.w));
    state(object, "scale", scale != Vec3{1.0F, 1.0F, 1.0F},
          std::format("[{}, {}, {}]", scale.x, scale.y, scale.z));
}

/// The components of a prefab entity with those of an override in them.
[[nodiscard]] JsonList merged(JsonList components, const JsonList& overrides) {
    for (const JsonItem& item : overrides.items) {
        const JsonItem* present = components.find(item.key);
        if (item.value == "null") {
            components.erase(item.key);
        } else if (present == nullptr) {
            components.set(item.key, item.value);
        } else {
            JsonList fields = split(present->value);
            for (const JsonItem& field : split(item.value).items) {
                fields.set(field.key, field.value);
            }
            components.set(item.key, join(fields));
        }
    }
    return components;
}

} // namespace

Result<std::string> addGroup(std::string_view scene, std::string_view name, std::uint64_t parent) {
    const auto metadata = runtime::parseSceneMetadata(scene);
    if (!metadata) {
        return std::unexpected(metadata.error());
    }
    if (const auto known = checkGroup(*metadata, parent); !known) {
        return std::unexpected(known.error());
    }
    auto parts = partsOf(scene);
    if (!parts) {
        return std::unexpected(parts.error());
    }
    JsonList group;
    group.set("id", std::format("{}", nextId(metadata->groups)));
    group.set("name", toJsonString(name));
    state(group, "parent", parent != 0, std::format("{}", parent));
    group.set("members", "[]");
    parts->append(kGroups, group);
    return parts->text();
}

Result<std::string> renameGroup(std::string_view scene, std::uint64_t group,
                                std::string_view name) {
    return changeObject(scene, kGroups, group,
                        [&](JsonList& object) { object.set("name", toJsonString(name)); });
}

Result<std::string> removeGroup(std::string_view scene, std::uint64_t group) {
    const auto metadata = runtime::parseSceneMetadata(scene);
    if (!metadata) {
        return std::unexpected(metadata.error());
    }
    const auto removed = std::ranges::find(metadata->groups, group, &runtime::SceneGroup::id);
    if (removed == metadata->groups.end()) {
        return makeError(ErrorCode::NotFound, std::format("no group with id {}", group));
    }
    Result<std::string> text = std::string(scene);
    const auto toParent = [&](JsonList& object, std::string_view key) {
        state(object, key, removed->parent != 0, std::format("{}", removed->parent));
    };
    for (const runtime::SceneGroup& child : metadata->groups) {
        if (child.parent == group) {
            text = text.and_then([&](const std::string& now) {
                return changeObject(now, kGroups, child.id,
                                    [&](JsonList& object) { toParent(object, "parent"); });
            });
        }
    }
    for (const runtime::PrefabInstance& instance : metadata->prefabs) {
        if (instance.group == group) {
            text = text.and_then([&](const std::string& now) {
                return changeObject(now, kPrefabs, instance.id,
                                    [&](JsonList& object) { toParent(object, "group"); });
            });
        }
    }
    for (const std::uint64_t member : removed->members) {
        text = text.and_then(
            [&](const std::string& now) { return setEntityGroup(now, member, removed->parent); });
    }
    return text.and_then([&](const std::string& now) { return removeObject(now, kGroups, group); });
}

Result<std::string> setEntityGroup(std::string_view scene, std::uint64_t entity,
                                   std::uint64_t group) {
    const auto metadata = runtime::parseSceneMetadata(scene);
    if (!metadata) {
        return std::unexpected(metadata.error());
    }
    if (const auto known = checkGroup(*metadata, group); !known) {
        return std::unexpected(known.error());
    }
    Result<std::string> text = std::string(scene);
    for (const runtime::SceneGroup& each : metadata->groups) {
        const bool member = std::ranges::contains(each.members, entity);
        if (member == (each.id == group)) {
            continue;
        }
        std::vector<std::uint64_t> members = each.members;
        if (member) {
            std::erase(members, entity);
        } else {
            members.push_back(entity);
        }
        text = text.and_then([&](const std::string& now) {
            return changeObject(now, kGroups, each.id,
                                [&](JsonList& object) { object.set("members", arrayOf(members)); });
        });
    }
    return text;
}

Result<std::string> moveToGroup(std::string_view scene, std::uint64_t group,
                                std::span<const std::uint64_t> entities,
                                std::span<const std::uint64_t> instances) {
    Result<std::string> text = std::string(scene);
    for (const std::uint64_t entity : entities) {
        text = text.and_then(
            [&](const std::string& now) { return setEntityGroup(now, entity, group); });
    }
    for (const std::uint64_t instance : instances) {
        text = text.and_then(
            [&](const std::string& now) { return setPrefabGroup(now, instance, group); });
    }
    return text;
}

Result<std::string> addPrefabInstance(std::string_view scene, runtime::PrefabInstance instance) {
    const auto metadata = runtime::parseSceneMetadata(scene);
    if (!metadata) {
        return std::unexpected(metadata.error());
    }
    if (const auto known = checkGroup(*metadata, instance.group); !known) {
        return std::unexpected(known.error());
    }
    auto parts = partsOf(scene);
    if (!parts) {
        return std::unexpected(parts.error());
    }
    JsonList object;
    object.set("id", std::format("{}", instance.id != 0 ? instance.id : nextId(metadata->prefabs)));
    state(object, "name", !instance.name.empty(), toJsonString(instance.name));
    object.set("prefab", toJsonString(toString(instance.prefab)));
    setPlace(object, instance.position, instance.rotation, instance.scale);
    state(object, "group", instance.group != 0, std::format("{}", instance.group));
    if (!instance.overridesJson.empty()) {
        JsonList overrides;
        for (const auto& [member, components] : instance.overridesJson) {
            overrides.set(std::format("{}", member), spaced(components));
        }
        object.set(kOverrides, join(overrides));
    }
    parts->append(kPrefabs, object);
    return parts->text();
}

Result<std::string> removePrefabInstance(std::string_view scene, std::uint64_t instance) {
    return removeObject(scene, kPrefabs, instance);
}

Result<std::string> placePrefabInstance(std::string_view scene, std::uint64_t instance,
                                        const Vec3d& position, const Quat& rotation,
                                        const Vec3& scale) {
    return changeObject(scene, kPrefabs, instance,
                        [&](JsonList& object) { setPlace(object, position, rotation, scale); });
}

Result<std::string> renamePrefabInstance(std::string_view scene, std::uint64_t instance,
                                         std::string_view name) {
    return changeObject(scene, kPrefabs, instance, [&](JsonList& object) {
        state(object, "name", !name.empty(), toJsonString(name));
    });
}

Result<std::string> setPrefabGroup(std::string_view scene, std::uint64_t instance,
                                   std::uint64_t group) {
    const auto known = runtime::parseSceneMetadata(scene).and_then(
        [&](const runtime::SceneSourceMetadata& metadata) { return checkGroup(metadata, group); });
    if (!known) {
        return std::unexpected(known.error());
    }
    return changeObject(scene, kPrefabs, instance, [&](JsonList& object) {
        state(object, "group", group != 0, std::format("{}", group));
    });
}

Result<std::string> setPrefabOverride(std::string_view scene, std::uint64_t instance,
                                      std::uint64_t member, std::string_view component,
                                      std::string_view value) {
    return changeObject(scene, kPrefabs, instance, [&](JsonList& object) {
        const std::string key = std::format("{}", member);
        const JsonItem* present = object.find(kOverrides);
        JsonList overrides = present != nullptr ? split(present->value) : JsonList{};
        const JsonItem* of = overrides.find(key);
        JsonList components = of != nullptr ? split(of->value) : JsonList{};
        components.set(component, std::string(value));
        overrides.set(key, join(components));
        object.set(kOverrides, join(overrides));
    });
}

Result<std::string> revertPrefabOverride(std::string_view scene, std::uint64_t instance,
                                         std::uint64_t member, std::string_view component) {
    return changeObject(scene, kPrefabs, instance, [&](JsonList& object) {
        const JsonItem* present = object.find(kOverrides);
        JsonList overrides = present != nullptr ? split(present->value) : JsonList{};
        const std::string key = std::format("{}", member);
        if (const JsonItem* of = overrides.find(key); of != nullptr && !component.empty()) {
            JsonList components = split(of->value);
            components.erase(component);
            overrides.set(key, join(components));
        }
        std::erase_if(overrides.items, [&](const JsonItem& item) {
            return member == 0 || split(item.value).items.empty() ||
                   (component.empty() && item.key == key);
        });
        state(object, kOverrides, !overrides.items.empty(), join(overrides));
    });
}

Result<std::string>
applyPrefabOverridesToSource(std::string_view prefab,
                             const std::map<std::uint64_t, std::string>& overrides) {
    Result<std::string> text = std::string(prefab);
    for (const auto& [member, components] : overrides) {
        text = text.and_then([&](const std::string& now) {
            return changeObject(now, kEntities, member, [&](JsonList& entity) {
                const JsonItem* present = entity.find("components");
                entity.set("components",
                           join(merged(present != nullptr ? split(present->value) : JsonList{},
                                       split(components))));
            });
        });
    }
    return text;
}

} // namespace kagami::editor
