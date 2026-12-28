// SPDX-License-Identifier: Apache-2.0
#include "edit_scene.hpp"

#include "animate.hpp"
#include "camera.hpp"
#include "physics_sync.hpp"
#include "sequence.hpp"
#include "soundtrack.hpp"
#include "structure.hpp"
#include "validation.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <string>
#include <utility>

namespace kagami::runtime {
namespace {

/// Each once.
[[nodiscard]] std::vector<Entity> entitiesOf(const EditScene& edit) {
    std::vector<Entity> entities = edit.removed;
    for (const ComponentEdit& component : edit.components) {
        entities.push_back(component.entity);
    }
    std::ranges::sort(entities, {}, &Entity::packed);
    entities.erase(std::ranges::unique(entities).begin(), entities.end());
    return entities;
}

[[nodiscard]] Result<void> setValues(Registry& registry, const EditScene& edit) {
    for (const ComponentEdit& component : edit.components) {
        if (!registry.alive(component.entity)) {
            return makeError(ErrorCode::NotFound, "no entity with that id");
        }
        const std::uint32_t id = component.component;
        if (id >= kComponentCount || derivedComponent(id)) {
            return makeError(ErrorCode::InvalidArgument, "no component that an edit may change");
        }
        if (component.value.empty()) {
            registry.remove(component.entity, id);
            continue;
        }
        if (component.value.size() != kComponents[id].info->size) {
            return makeError(ErrorCode::InvalidArgument, "a component of another size");
        }
        std::memcpy(registry.add(component.entity, id), component.value.data(),
                    component.value.size());
    }
    for (const ResourceEdit& resource : edit.resources) {
        const std::uint32_t id = resource.resource;
        if (id >= kResourceCount || derivedResource(id)) {
            return makeError(ErrorCode::InvalidArgument, "no resource that an edit may change");
        }
        if (resource.value.size() != kResources[id].info->size) {
            return makeError(ErrorCode::InvalidArgument, "a resource of another size");
        }
        std::memcpy(registry.resource(id), resource.value.data(), resource.value.size());
    }
    for (const Entity entity : edit.removed) {
        if (!registry.alive(entity)) {
            return makeError(ErrorCode::NotFound, "no entity with that id");
        }
        for (std::uint32_t id = 0; id < kComponentCount; ++id) {
            registry.remove(entity, id);
        }
    }
    return {};
}

/// What a changed entity names has to be there, as in World::create().
[[nodiscard]] Result<void> loadNamed(SimulationLibrary* library, const Registry& registry,
                                     Entity entity) {
    const auto* body = registry.get<RigidBody>(entity);
    if ((body != nullptr || registry.get<Character>(entity) != nullptr) &&
        registry.get<Transform>(entity) == nullptr) {
        return makeError(ErrorCode::InvalidArgument,
                         "an entity with a RigidBody or a Character needs a Transform");
    }
    if (body != nullptr) {
        if (auto loaded = loadRigidBody(library, *body); !loaded) {
            return loaded;
        }
    }
    if (auto loaded = loadMotion(library, MotionParts::of(registry, entity)); !loaded) {
        return loaded;
    }
    const auto* sequence = registry.get<Sequence>(entity);
    return sequence != nullptr ? loadSequence(library, *sequence) : Result<void>{};
}

/// Both have the same `T`, or none.
template <typename T>
[[nodiscard]] bool same(const Registry& a, const Registry& b, Entity entity) {
    const T* left = a.get<T>(entity);
    const T* right = b.get<T>(entity);
    if (left == nullptr || right == nullptr) {
        return left == right;
    }
    // Their padding is a field, and 0.0 beside -0.0 is only one more thing to bring up to date.
    // NOLINTNEXTLINE(bugprone-suspicious-memory-comparison,cert-exp42-c,cert-flp37-c): see above
    return std::memcmp(left, right, sizeof(T)) == 0;
}

/// Puts a changed entity at rest: nothing to interpolate, no way that it still walks.
void putAtRest(Registry& registry, const Registry& before, Entity entity) {
    settlePlayback(registry, entity);
    if (auto* agent = registry.get<NavAgent>(entity); agent != nullptr) {
        agent->replan = 0;
    }
    auto* transform = registry.get<Transform>(entity);
    if (transform == nullptr) {
        registry.remove<PreviousTransform>(entity);
        return;
    }
    *transform = *validated(*transform); // Normalizes the rotation.
    if (same<Transform>(before, registry, entity)) {
        return;
    }
    const auto* previous = before.get<PreviousTransform>(entity);
    const PreviousTransform placed{.value = *transform,
                                   .teleports = previous != nullptr ? previous->teleports + 1 : 0};
    registry.set(entity, placed);
}

/// Brings the body, the character and the joint of `entity` from `before` to `registry`. True when
/// its body is another one now, which the joints that name it do not know.
[[nodiscard]] bool syncPhysics(EntityPhysics& physics, const Registry& before,
                               const Registry& registry, Entity entity) {
    const auto* transform = registry.get<Transform>(entity);
    if (same<RigidBody>(before, registry, entity) && same<Character>(before, registry, entity)) {
        if (before.get<Joint>(entity) != nullptr && registry.get<Joint>(entity) == nullptr) {
            physics.world.removeJoint(jointOf(entity));
        }
        if (transform != nullptr && !same<Transform>(before, registry, entity)) {
            teleportPhysics(physics, registry, entity, *transform);
        }
        return false;
    }
    removePhysics(physics, before, entity);
    if (const auto* body = registry.get<RigidBody>(entity); body != nullptr) {
        addBody(physics, entity, *body, *transform);
    } else if (const auto* character = registry.get<Character>(entity); character != nullptr) {
        addCharacter(physics, entity, *character, *transform);
    }
    return true;
}

/// Whether the edit concerns what the world is seen through.
[[nodiscard]] bool changesView(const EditScene& edit) {
    constexpr ComponentMask kView = componentMask<VirtualCamera, CameraRig, Sequence>();
    return std::ranges::contains(edit.resources, kResourceId<Camera>, &ResourceEdit::resource) ||
           std::ranges::any_of(edit.components, [](const ComponentEdit& component) {
               return (kView & (ComponentMask{1} << component.component)) != 0;
           });
}

} // namespace

Result<Registry> editedRegistry(const Registry& registry, SimulationLibrary* library,
                                const EditScene& edit) {
    if (edit.created > kMaxEntities || registry.size() + edit.created > kMaxEntities) {
        return makeError(ErrorCode::OutOfMemory,
                         std::format("a world holds at most {} entities", kMaxEntities));
    }
    Registry edited = registry;
    for (std::uint32_t i = 0; i < edit.created; ++i) {
        [[maybe_unused]] const Entity created = edited.create();
    }
    if (auto set = setValues(edited, edit); !set) {
        return std::unexpected(set.error());
    }
    if (auto valid = validateLoaded(edited); !valid) {
        return std::unexpected(valid.error());
    }
    const PrefabLoad load = loadOf(edited);
    if (auto room = validatePhysicsSize(load.bodies, load.characters); !room) {
        return std::unexpected(room.error());
    }
    for (const Entity entity : entitiesOf(edit)) {
        if (auto loaded = loadNamed(library, edited, entity); !loaded) {
            return std::unexpected(loaded.error());
        }
        putAtRest(edited, registry, entity);
    }
    return edited;
}

void applyEdit(Registry& registry, EntityPhysics& physics, std::vector<Message>& messages,
               Registry edited, const EditScene& edit, std::uint64_t tick) {
    const Registry before = std::exchange(registry, std::move(edited));
    const std::vector<Entity> entities = entitiesOf(edit);
    std::vector<Entity> replaced;
    for (const Entity entity : entities) {
        if (syncPhysics(physics, before, registry, entity)) {
            replaced.push_back(entity);
        }
    }
    for (const Entity entity : entities) { // All bodies exist now.
        if (registry.get<Joint>(entity) != nullptr) {
            syncJoint(physics, registry, entity);
        }
    }
    for (const Entity entity : replaced) {
        syncJointsOf(physics, registry, entity);
    }
    for (const Entity entity : edit.removed) {
        removeEntity(registry, physics, messages, entity);
    }
    if (std::ranges::contains(edit.resources, kResourceId<Music>, &ResourceEdit::resource)) {
        startMusic(registry.resource<Music>(), before.resource<Music>(), tick);
    }
    if (changesView(edit)) {
        startView(registry, physics);
    }
}

} // namespace kagami::runtime
