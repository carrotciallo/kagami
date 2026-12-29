// SPDX-License-Identifier: Apache-2.0
#include "entity_edits.hpp"

#include "entity_fields.hpp"

#include <kagami/runtime/scene_io.hpp>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <format>
#include <map>
#include <numbers>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace kagami::editor {
namespace {

using runtime::Entity;
using runtime::Registry;
using Bytes = std::vector<std::byte>;

template <typename T>
[[nodiscard]] runtime::ComponentEdit put(Entity entity, const T& value) {
    const auto bytes = std::as_bytes(std::span(&value, 1));
    return {.entity = entity,
            .component = runtime::kComponentId<T>,
            .value = {bytes.begin(), bytes.end()}};
}

[[nodiscard]] runtime::Name nameFrom(std::string_view text) {
    runtime::Name name;
    std::ranges::copy(text, name.value.begin());
    return name;
}

/// Gives out names and keys that no entity has.
class Unused {
public:
    explicit Unused(const Registry& scene) {
        for (const Entity entity : scene.entities()) {
            names_.emplace(runtime::nameOf(scene, entity));
            if (const auto* persistent = scene.get<runtime::Persistent>(entity)) {
                keys_.insert(persistent->key);
            }
        }
    }

    /// `wanted`, or with another number at its end: "crate 2" for "crate" and for "crate 1".
    [[nodiscard]] runtime::Name name(std::string_view wanted) {
        if (wanted.empty() || names_.emplace(wanted).second) {
            return nameFrom(wanted);
        }
        const std::size_t digits = wanted.find_last_not_of("0123456789") + 1;
        const bool numbered = digits > 1 && digits < wanted.size() && wanted[digits - 1] == ' ';
        const std::string_view base = numbered ? wanted.substr(0, digits - 1) : wanted;
        for (std::size_t number = 2;; ++number) {
            const std::string next = std::format("{} {}", base, number);
            if (next.size() >= sizeof(runtime::Name)) {
                return nameFrom(wanted); // No room for a number; names may repeat.
            }
            if (names_.insert(next).second) {
                return nameFrom(next);
            }
        }
    }
    [[nodiscard]] std::uint32_t key(std::uint32_t wanted) {
        while (wanted == 0 || !keys_.insert(wanted).second) {
            ++wanted;
        }
        return wanted;
    }

private:
    std::set<std::string, std::less<>> names_;
    std::set<std::uint32_t> keys_;
};

/// What names an entity that was not copied along.
enum class Outside : std::uint8_t { Keep, Clear };

/// The components of `entities` for their copies.
[[nodiscard]] std::vector<runtime::ComponentEdit>
copyComponents(const Registry& from, const std::map<Entity, Entity, ByIndex>& copies,
               Outside outside) {
    std::vector<runtime::ComponentEdit> components;
    for (const auto& [entity, copy] : copies) {
        for (std::uint32_t id = 0; id < runtime::kComponentCount; ++id) {
            const void* value = from.component(entity, id);
            if (value == nullptr || id == runtime::kComponentId<runtime::PreviousTransform>) {
                continue;
            }
            const reflect::TypeInfo& type = *runtime::kComponents[id].info;
            Bytes bytes(type.size);
            std::memcpy(bytes.data(), value, type.size);
            if (outside == Outside::Clear) {
                (void)clearEntities(type, bytes,
                                    [&](Entity named) { return !copies.contains(named); });
            }
            mapEntities(type, bytes, [&](Entity named) {
                const auto found = copies.find(named);
                return found != copies.end() ? found->second : named;
            });
            components.push_back({.entity = copy, .component = id, .value = std::move(bytes)});
        }
    }
    return components;
}

/// Adds copies of `entities`, which are of `from`, to `into`.
[[nodiscard]] runtime::EditScene insert(const Registry& into, const Registry& from,
                                        std::span<const Entity> entities) {
    std::map<Entity, Entity, ByIndex> copies;
    for (const Entity entity : entities) {
        copies.emplace(entity, into.upcoming(static_cast<std::uint32_t>(copies.size())));
    }
    runtime::EditScene edit{.created = static_cast<std::uint32_t>(copies.size()),
                            .components = copyComponents(from, copies, Outside::Keep)};
    Unused unused(into);
    for (runtime::ComponentEdit& component : edit.components) {
        if (component.component == runtime::kComponentId<runtime::Name>) {
            runtime::Name name;
            std::memcpy(&name, component.value.data(), sizeof(name));
            component = put(component.entity, unused.name(name.value.data()));
        } else if (component.component == runtime::kComponentId<runtime::Persistent>) {
            runtime::Persistent persistent;
            std::memcpy(&persistent, component.value.data(), sizeof(persistent));
            component =
                put(component.entity, runtime::Persistent{.key = unused.key(persistent.key)});
        }
    }
    return edit;
}

constexpr runtime::Light kSpotLight{
    .kind = runtime::LightKind::Spot, .intensity = 1000.0F, .innerCone = 0.4F, .outerCone = 0.6F};

} // namespace

runtime::EditScene createEntity(const Registry& scene, NewEntity kind, const Vec3d& position) {
    const Entity entity = scene.upcoming(0);
    const auto make = [&](std::string_view name, const std::optional<runtime::Light>& light) {
        runtime::Transform transform{.position = position};
        if (light) {
            transform.rotation = quatFromAxisAngle({-1, 0, 0}, std::numbers::pi_v<float> / 2.0F);
        }
        runtime::EditScene edit{
            .created = 1,
            .components = {put(entity, Unused(scene).name(name)), put(entity, transform)}};
        if (light) {
            edit.components.push_back(put(entity, *light));
        }
        return edit;
    };
    switch (kind) {
    case NewEntity::Empty:
        return make("Empty", std::nullopt);
    case NewEntity::Spot:
        return make("Spot light", kSpotLight);
    case NewEntity::Rect:
        return make("Rect light",
                    runtime::Light{.kind = runtime::LightKind::Rect, .intensity = 5000.0F});
    case NewEntity::Sun:
        return make("Sun", runtime::Light{.kind = runtime::LightKind::Sun,
                                          .intensity = 100'000.0F,
                                          .angularRadius = 0.004654F});
    }
    std::unreachable();
}

runtime::EditScene addComponent(const Registry& scene, std::span<const Entity> entities,
                                std::uint32_t component, const Guid& asset) {
    runtime::EditScene edit;
    Unused unused(scene);
    const reflect::TypeOps& type = runtime::kComponents[component];
    const auto named = std::ranges::find_if(
        type.info->fields, [](const reflect::FieldInfo& f) { return !f.hints.asset.empty(); });
    for (const Entity entity : entities) {
        if (scene.component(entity, component) != nullptr) {
            continue;
        }
        Bytes bytes(type.info->size);
        type.construct(bytes.data());
        if (component == runtime::kComponentId<runtime::Persistent>) {
            const runtime::Persistent persistent{.key = unused.key(1)};
            std::memcpy(bytes.data(), &persistent, sizeof(persistent));
        } else if (component == runtime::kComponentId<runtime::Joint> &&
                   scene.get<runtime::RigidBody>(entity) != nullptr) {
            const runtime::Joint joint{.a = entity}; // Most joints stand at one of their bodies.
            std::memcpy(bytes.data(), &joint, sizeof(joint));
        } else if (component == runtime::kComponentId<runtime::Light>) {
            std::memcpy(bytes.data(), &kSpotLight, sizeof(kSpotLight)); // The default is dark.
        } else if (named != type.info->fields.end() && !asset.isNull()) {
            if (named->kind == reflect::FieldKind::Guid) {
                std::memcpy(&bytes[named->offset], &asset, sizeof(asset));
            } else { // A script goes by the text of its GUID.
                const std::string text = toString(asset);
                std::memcpy(&bytes[named->offset], text.data(), text.size());
            }
        }
        edit.components.push_back(
            {.entity = entity, .component = component, .value = std::move(bytes)});
    }
    return edit;
}

runtime::EditScene duplicateEntities(const Registry& scene, std::span<const Entity> entities) {
    return insert(scene, scene, entities);
}

std::string copyEntities(const Registry& scene, std::span<const Entity> entities,
                         const Vec3d& origin) {
    Registry copy;
    std::map<Entity, Entity, ByIndex> copies;
    for (const Entity entity : entities) {
        copies.emplace(entity, copy.create());
    }
    for (const runtime::ComponentEdit& component : copyComponents(scene, copies, Outside::Clear)) {
        std::memcpy(copy.add(component.entity, component.component), component.value.data(),
                    component.value.size());
    }
    for (const Entity entity : copy.entities()) {
        if (auto* transform = copy.get<runtime::Transform>(entity)) {
            transform->position = transform->position - origin;
        }
    }
    return runtime::writeSceneJson(copy);
}

Result<runtime::EditScene> pasteEntities(const Registry& scene, std::string_view text) {
    return runtime::parseSceneJson(text).transform([&](const Registry& copy) {
        std::vector<Entity> entities;
        for (const Entity entity : copy.entities()) {
            entities.push_back(entity);
        }
        return insert(scene, copy, entities);
    });
}

} // namespace kagami::editor
