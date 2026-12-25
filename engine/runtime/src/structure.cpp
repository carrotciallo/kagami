// SPDX-License-Identifier: Apache-2.0
#include "structure.hpp"

#include "animate.hpp"
#include "navigate.hpp"
#include "physics_sync.hpp"
#include "validation.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

/// `point` of the prefab in the world. Exact without a rotation.
[[nodiscard]] Vec3d place(const SpawnPrefab& spawn, const Vec3d& point) {
    const Quat& q = spawn.rotation;
    if (q == Quat{}) {
        return spawn.position + point;
    }
    const auto cross = [](const Vec3d& a, const Vec3d& b) {
        return Vec3d{(a.y * b.z) - (a.z * b.y), (a.z * b.x) - (a.x * b.z),
                     (a.x * b.y) - (a.y * b.x)};
    };
    const Vec3d u{q.x, q.y, q.z};
    const Vec3d half = cross(u, point);
    const Vec3d t{2.0 * half.x, 2.0 * half.y, 2.0 * half.z};
    const Vec3d turned = cross(u, t);
    const double w = q.w;
    return spawn.position + point + Vec3d{w * t.x, w * t.y, w * t.z} + turned;
}

/// Points the Entity fields of the component `id` in `storage` at the new entities, `created` by
/// index in the prefab.
void mapEntities(std::uint32_t id, void* storage, std::span<const Entity> created) {
    const reflect::TypeInfo& info = *kComponents[id].info;
    const std::span bytes(static_cast<std::byte*>(storage), info.size);
    for (const reflect::FieldInfo& field : info.fields) {
        if (field.kind != reflect::FieldKind::Entity) {
            continue;
        }
        Entity entity;
        std::memcpy(&entity, bytes.subspan(field.offset).data(), sizeof(entity));
        // validateLoaded() accepted only entities of the prefab and none.
        if (entity.isValid()) {
            entity = created[entity.index()];
            std::memcpy(bytes.subspan(field.offset).data(), &entity, sizeof(entity));
        }
    }
}

/// The components of the new `entity` that depend on where the prefab goes.
void placeEntity(Registry& registry, Entity entity, const SpawnPrefab& spawn) {
    if (auto* transform = registry.get<Transform>(entity); transform != nullptr) {
        transform->position = place(spawn, transform->position);
        transform->rotation = normalize(spawn.rotation * transform->rotation);
        const Transform placed = *transform;
        registry.set(entity, PreviousTransform{.value = placed});
    }
    if (auto* joint = registry.get<Joint>(entity); joint != nullptr && !joint->b.isValid()) {
        joint->anchorB = place(spawn, joint->anchorB); // World space.
        joint->axisB = rotate(spawn.rotation, joint->axisB);
        joint->normalB = rotate(spawn.rotation, joint->normalB);
    }
    settlePlayback(registry, entity);
    if (auto* rig = registry.get<CameraRig>(entity); rig != nullptr) {
        // Exact for quarter turns about the axes.
        const Vec3d a = place(spawn, rig->boundsMin);
        const Vec3d b = place(spawn, rig->boundsMax);
        rig->boundsMin = {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)};
        rig->boundsMax = {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)};
    }
    if (auto* agent = registry.get<NavAgent>(entity); agent != nullptr) {
        agent->goal = place(spawn, agent->goal);
        agent->replan = 0;
    }
}

} // namespace

PrefabLoad& PrefabLoad::operator+=(const PrefabLoad& other) noexcept {
    entities += other.entities;
    bodies += other.bodies;
    characters += other.characters;
    decals += other.decals;
    fogVolumes += other.fogVolumes;
    suns += other.suns;
    return *this;
}

PrefabLoad loadOf(const Registry& registry, std::span<const Entity> entities) {
    PrefabLoad load{.entities = entities.size()};
    for (const Entity entity : entities) {
        const std::size_t character = registry.get<Character>(entity) != nullptr ? 1U : 0U;
        load.characters += character;
        load.bodies += character + (registry.get<RigidBody>(entity) != nullptr ? 1 : 0);
        load.decals += registry.get<Decal>(entity) != nullptr ? 1U : 0U;
        load.fogVolumes += registry.get<FogVolume>(entity) != nullptr ? 1U : 0U;
        const auto* light = registry.get<Light>(entity);
        load.suns += light != nullptr && light->kind == LightKind::Sun ? 1 : 0;
    }
    return load;
}

PrefabLoad loadOf(const Registry& prefab) {
    return loadOf(prefab, std::ranges::to<std::vector>(prefab.entities()));
}

Result<void> validateLights(const PrefabLoad& load) {
    if (load.suns > 1) {
        return makeError(ErrorCode::InvalidArgument, "a world holds at most one Sun light");
    }
    if (load.decals > kMaxDecals) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("a world holds at most {} decals", kMaxDecals));
    }
    if (load.fogVolumes > kMaxFogVolumes) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("a world holds at most {} fog volumes", kMaxFogVolumes));
    }
    return {};
}

Result<void> validateSpawn(const Registry& registry, const EntityPhysics& physics,
                           const Registry& prefab, const SpawnPrefab& spawn,
                           const PrefabLoad& pending) {
    if (auto valid = validated(Transform{.position = spawn.position, .rotation = spawn.rotation});
        !valid) {
        return std::unexpected(valid.error());
    }
    if (spawn.name.size() >= sizeof(Name::value) || spawn.name.contains('\0')) {
        return makeError(ErrorCode::InvalidArgument,
                         "entity names hold at most 63 bytes, none of them NUL");
    }
    if (spawn.state) {
        if (auto valid = validateScriptState(*spawn.state); !valid) {
            return valid;
        }
    }
    bool persistent = false;
    prefab.each<const Persistent>([&persistent](Entity, const Persistent&) { persistent = true; });
    if (persistent) {
        return makeError(ErrorCode::InvalidArgument,
                         "a prefab with a Persistent component loads only as a level: every copy "
                         "would have its key");
    }
    PrefabLoad load = loadOf(prefab);
    if (load.suns != 0) {
        load.suns +=
            static_cast<std::size_t>(std::ranges::count_if(registry.entities(), [&](Entity e) {
                const auto* light = registry.get<Light>(e);
                return light != nullptr && light->kind == LightKind::Sun;
            }));
    }
    if (load.decals != 0) {
        load.decals += decalCount(registry);
    }
    if (load.fogVolumes != 0) {
        load.fogVolumes += fogVolumeCount(registry);
    }
    load += pending;
    if (auto valid = validateLights(load); !valid) {
        return valid;
    }
    if (registry.size() + load.entities > kMaxEntities) {
        return makeError(ErrorCode::OutOfMemory,
                         std::format("prefabs fill a world up to {} entities", kMaxEntities));
    }
    for (const Entity entity : prefab.entities()) {
        const auto* transform = prefab.get<Transform>(entity);
        const auto* joint = prefab.get<Joint>(entity);
        const auto* agent = prefab.get<NavAgent>(entity);
        if ((transform != nullptr && !inWorld(place(spawn, transform->position))) ||
            (agent != nullptr && !inWorld(place(spawn, agent->goal))) ||
            (joint != nullptr && !joint->b.isValid() && !inWorld(place(spawn, joint->anchorB)))) {
            return makeError(ErrorCode::InvalidArgument,
                             "the prefab would reach outside of the world");
        }
    }
    return validateRoom(physics, load.bodies, load.characters);
}

Entity spawnPrefab(Registry& registry, EntityPhysics& physics, const Registry& prefab,
                   const SpawnPrefab& spawn, std::span<const Entity> standIns) {
    SpawnPrefab placement = spawn;
    placement.rotation = normalize(spawn.rotation);
    // By index in the prefab.
    std::vector<Entity> created(standIns.begin(), standIns.end());
    created.resize(prefab.slotCount());
    std::vector<Entity> sources = std::ranges::to<std::vector>(prefab.entities());
    std::erase_if(sources, [&](Entity source) { return created[source.index()].isValid(); });
    Entity first;
    for (const Entity source : sources) {
        const ComponentMask mask = prefab.mask(source);
        const Entity entity = registry.create(mask);
        created[source.index()] = entity;
        first = first.isValid() ? first : entity;
        for (std::uint32_t id = 0; id < kComponentCount; ++id) {
            if ((mask & (ComponentMask{1} << id)) != 0) {
                std::memcpy(registry.component(entity, id), prefab.component(source, id),
                            kComponents[id].info->size);
            }
        }
    }
    for (const Entity source : sources) {
        const Entity entity = created[source.index()];
        for (std::uint32_t id = 0; id < kComponentCount; ++id) {
            if (void* storage = registry.component(entity, id); storage != nullptr) {
                mapEntities(id, storage, created);
            }
        }
        placeEntity(registry, entity, placement);
        if (const auto* body = registry.get<RigidBody>(entity); body != nullptr) {
            addBody(physics, entity, *body, *registry.get<Transform>(entity));
        } else if (const auto* character = registry.get<Character>(entity); character != nullptr) {
            addCharacter(physics, entity, *character, *registry.get<Transform>(entity));
        }
    }
    for (const Entity source : sources) {
        const Entity entity = created[source.index()];
        if (registry.get<Joint>(entity) != nullptr) {
            syncJoint(physics, registry, entity); // All bodies exist now.
        }
    }
    if (!spawn.name.empty()) {
        Name name{};
        std::memcpy(name.value.data(), spawn.name.data(), spawn.name.size());
        registry.set(first, name);
    }
    if (spawn.state) {
        registry.set(first, *spawn.state);
    }
    return first;
}

void removeEntity(Registry& registry, EntityPhysics& physics, std::vector<Message>& messages,
                  Entity entity) {
    removePhysics(physics, registry, entity);
    detachJoints(registry, entity);
    registry.each<IkTarget>([entity](Entity, IkTarget& target) {
        if (target.model == entity) {
            target.model = {};
        }
    });
    registry.each<CameraRig>([entity](Entity, CameraRig& rig) {
        if (rig.target == entity) {
            rig.target = {};
        }
    });
    auto& view = registry.resource<CameraView>();
    view.entity = view.entity == entity ? Entity{} : view.entity;
    view.sequence = view.sequence == entity ? Entity{} : view.sequence;
    registry.destroy(entity);
    std::erase_if(messages, [entity](const Message& m) { return m.to == entity; });
}

void teleportEntity(Registry& registry, EntityPhysics& physics, Entity entity,
                    const Transform& transform) {
    const auto* previous = registry.get<PreviousTransform>(entity);
    const std::uint32_t teleports = previous != nullptr ? previous->teleports : 0;
    *registry.get<Transform>(entity) = transform;
    registry.set(entity, PreviousTransform{.value = transform, .teleports = teleports + 1});
    teleportPhysics(physics, registry, entity, transform);
    if (auto* agent = registry.get<NavAgent>(entity); agent != nullptr) {
        agent->replan = 0;
    }
}

bool placeable(const Registry& registry, Entity entity) {
    const auto* body = registry.get<RigidBody>(entity);
    return registry.get<Transform>(entity) != nullptr &&
           registry.get<Character>(entity) == nullptr &&
           (body == nullptr || body->motion == MotionType::Kinematic);
}

void pushSound(std::vector<SoundEvent>& sounds, const SoundStart& sound) {
    if (sounds.size() == World::kMaxSoundEvents) {
        sounds.erase(sounds.begin());
    }
    sounds.emplace_back(sound);
}

void pushError(std::vector<ScriptError>& errors, ScriptError error) {
    if (errors.size() == World::kMaxScriptErrors) {
        errors.erase(errors.begin());
    }
    errors.push_back(std::move(error));
}

Result<void> validateMessage(const Message& message) {
    if (message.name.empty() || message.name.size() > kMaxMessageName ||
        message.name.contains('\0') || !std::isfinite(message.value)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("a message has a name of 1 to {} bytes and a finite value",
                                     kMaxMessageName));
    }
    return {};
}

void write(BinaryWriter& out, const Message& message) {
    out.u64(message.tick);
    out.u64(message.to.packed());
    out.u64(message.from.packed());
    out.string(message.name);
    out.f64(message.value);
}

void read(BinaryReader& in, Message& message) {
    message.tick = in.u64();
    message.to = entityFromPacked(in.u64());
    message.from = entityFromPacked(in.u64());
    message.name = in.string();
    message.value = in.f64();
}

Result<std::uint64_t> delayTicks(double seconds) {
    constexpr double kMaxDelay = 3600.0;
    if (!(seconds >= 0.0) || !(seconds <= kMaxDelay)) { // NaN fails too.
        return makeError(ErrorCode::InvalidArgument, "a delay is 0 to 3600 seconds");
    }
    // A delay of n/60 s computed in a script may lie an ulp above n ticks.
    const double ticks = std::ceil((seconds * World::kTicksPerSecond) - 1e-6);
    return static_cast<std::uint64_t>(std::max(ticks, 0.0));
}

void queueMessage(std::vector<Message>& messages, Message message) {
    KAGAMI_ASSERT(messages.size() < kMaxMessages, "the caller checks for room");
    messages.insert(std::ranges::upper_bound(messages, message.tick, {}, &Message::tick),
                    std::move(message));
}

} // namespace kagami::runtime
