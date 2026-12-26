// SPDX-License-Identifier: Apache-2.0
#include "level.hpp"

#include "camera.hpp"
#include "physics_sync.hpp"
#include "soundtrack.hpp"
#include "structure.hpp"
#include "validation.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <map>
#include <ranges>
#include <span>
#include <utility>

namespace kagami::runtime {
namespace {

/// The entities with a Persistent component by its key.
[[nodiscard]] std::map<std::uint32_t, Entity> persistentEntities(const Registry& registry) {
    std::map<std::uint32_t, Entity> out;
    registry.each<const Persistent>([&out](Entity entity, const Persistent& persistent) {
        out.emplace(persistent.key, entity);
    });
    return out;
}

/// By index in `scene`: the kept entity with the same key, which is the same thing, only further
/// into the game. Invalid for the others.
[[nodiscard]] std::vector<Entity> standInsOf(const Registry& registry, const Registry& scene,
                                             std::span<const Entity> keep) {
    const std::map<std::uint32_t, Entity> named = persistentEntities(scene);
    std::vector<Entity> out(scene.slotCount());
    for (const Entity entity : keep) {
        const auto* persistent = registry.get<Persistent>(entity);
        const auto same = persistent != nullptr ? named.find(persistent->key) : named.end();
        if (same != named.end()) {
            out[same->second.index()] = entity;
        }
    }
    return out;
}

/// A copy of the component, if the entity has it.
template <typename T>
[[nodiscard]] std::optional<T> copyOf(const Registry& registry, Entity entity) {
    const T* component = registry.get<T>(entity);
    return component != nullptr ? std::optional(*component) : std::nullopt;
}

[[nodiscard]] Result<void> validateSaved(const SavedState& state) {
    for (const SavedEntity& entity : state.entities) {
        if (entity.transform) {
            if (auto valid = validated(*entity.transform); !valid) {
                return std::unexpected(valid.error());
            }
        }
        if (entity.state) {
            if (auto valid = validateScriptState(*entity.state); !valid) {
                return valid;
            }
        }
    }
    std::vector<std::uint32_t> keys = state.removed;
    std::ranges::transform(state.entities, std::back_inserter(keys), &SavedEntity::key);
    return validateKeys(std::move(keys));
}

} // namespace

Result<void> validateLevel(const Registry& registry, const Registry& scene,
                           const LoadLevel& command) {
    std::vector<Entity> keep = command.keep;
    std::ranges::sort(keep, {}, &Entity::packed);
    keep.erase(std::ranges::unique(keep).begin(), keep.end());
    if (!std::ranges::all_of(keep, [&](Entity entity) { return registry.alive(entity); })) {
        return makeError(ErrorCode::NotFound, "an entity to keep does not exist");
    }
    const std::vector<Entity> standIns = standInsOf(registry, scene, keep);
    std::vector<Entity> added = std::ranges::to<std::vector>(scene.entities());
    std::erase_if(added, [&](Entity entity) { return standIns[entity.index()].isValid(); });
    PrefabLoad load = loadOf(scene, added);
    load += loadOf(registry, keep);
    if (load.entities > kMaxEntities) {
        return makeError(ErrorCode::OutOfMemory,
                         std::format("a world holds at most {} entities", kMaxEntities));
    }
    return validateLights(load).and_then(
        [&] { return validatePhysicsSize(load.bodies, load.characters); });
}

Entity loadLevel(Registry& registry, EntityPhysics& physics, std::vector<Message>& messages,
                 const Registry& scene, const LoadLevel& command, std::uint64_t tick) {
    const auto kept = [&command](Entity entity) {
        return std::ranges::contains(command.keep, entity);
    };
    std::erase_if(messages, [&kept](const Message& message) { return !kept(message.to); });
    // Only kept entities survive to use these references. Resolve them before destroying slots.
    const auto removed = [&](Entity entity) { return registry.alive(entity) && !kept(entity); };
    for (const Entity entity : command.keep) {
        if (auto* joint = registry.get<Joint>(entity);
            joint != nullptr && (removed(joint->a) || removed(joint->b))) {
            joint->a = {};
            joint->b = {};
        }
        if (auto* target = registry.get<IkTarget>(entity);
            target != nullptr && removed(target->model)) {
            target->model = {};
        }
        if (auto* rig = registry.get<CameraRig>(entity); rig != nullptr && removed(rig->target)) {
            rig->target = {};
        }
        if (auto* agent = registry.get<NavAgent>(entity); agent != nullptr) {
            agent->replan = 0;
        }
    }
    // Preserve the entity-index order of physics removal and slot recycling. Scene resources
    // replace the entire old CameraView below.
    for (const Entity entity : std::ranges::to<std::vector>(registry.entities())) {
        if (!kept(entity)) {
            removePhysics(physics, registry, entity);
            registry.destroy(entity);
        }
    }
    // Scripts run and characters move in index order: keep that of the scene.
    registry.sortFree();
    const Music playing = registry.resource<Music>();
    for (std::uint32_t id = 0; id < kResourceCount; ++id) {
        std::memcpy(registry.resource(id), scene.resource(id), kResources[id].info->size);
    }
    startMusic(registry.resource<Music>(), playing, tick);
    registry.resource<Level>().scene = command.scene;
    const Entity first = spawnPrefab(registry, physics, scene, SpawnPrefab{.prefab = command.scene},
                                     standInsOf(registry, scene, command.keep));
    startView(registry, physics);
    return first;
}

SavedState saveState(const Registry& registry, const Registry& scene) {
    SavedState out{.level = registry.resource<Level>().scene};
    const std::map<std::uint32_t, Entity> present = persistentEntities(registry);
    for (const auto& [key, entity] : present) {
        out.entities.push_back({.key = key,
                                .transform = copyOf<Transform>(registry, entity),
                                .state = copyOf<ScriptState>(registry, entity)});
    }
    for (const auto& [key, entity] : persistentEntities(scene)) {
        if (!present.contains(key)) {
            out.removed.push_back(key);
        }
    }
    return out;
}

Result<void> restoreState(Registry& registry, EntityPhysics& physics,
                          std::vector<Message>& messages, const SavedState& state) {
    if (state.level.isNull() || state.level != registry.resource<Level>().scene) {
        return makeError(ErrorCode::InvalidArgument,
                         "the saved game belongs to the level " + toString(state.level));
    }
    if (auto valid = validateSaved(state); !valid) {
        return valid;
    }
    const std::map<std::uint32_t, Entity> present = persistentEntities(registry);
    for (const SavedEntity& saved : state.entities) {
        const auto found = present.find(saved.key);
        if (found == present.end()) {
            continue; // Not in this version of the level.
        }
        if (saved.transform && registry.get<Transform>(found->second) != nullptr) {
            teleportEntity(registry, physics, found->second, *validated(*saved.transform));
        }
        if (auto* values = registry.get<ScriptState>(found->second);
            saved.state && values != nullptr) {
            *values = *saved.state;
        }
    }
    for (const std::uint32_t key : state.removed) {
        if (const auto found = present.find(key); found != present.end()) {
            removeEntity(registry, physics, messages, found->second);
        }
    }
    return {};
}

} // namespace kagami::runtime
