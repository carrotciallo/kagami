// SPDX-License-Identifier: Apache-2.0
#pragma once

// Structural changes that commands and scripts share (docs/gameplay.md §4): prefabs, removal and
// teleports, with the physics and the messages of the entities they concern.

#include <kagami/core/binary_io.hpp>
#include <kagami/core/error.hpp>
#include <kagami/runtime/world.hpp>

#include <cstddef>
#include <span>
#include <vector>

namespace kagami::runtime {

/// What a prefab adds to the limits of a world.
struct PrefabLoad {
    std::size_t entities = 0;
    std::size_t bodies = 0; ///< With those of characters.
    std::size_t characters = 0;
    std::size_t decals = 0;
    std::size_t mirrors = 0;
    std::size_t fogVolumes = 0;
    std::size_t suns = 0;

    PrefabLoad& operator+=(const PrefabLoad& other) noexcept;
};
[[nodiscard]] PrefabLoad loadOf(const Registry& prefab);
[[nodiscard]] PrefabLoad loadOf(const Registry& registry, std::span<const Entity> entities);
/// Whether a world may hold the suns, decals, mirrors and fog volumes of `load`.
[[nodiscard]] Result<void> validateLights(const PrefabLoad& load);

/// Entities of a world past which nothing spawns prefabs.
inline constexpr std::size_t kMaxEntities = 65536;

/// Whether `prefab` (SimulationLibrary::prefab()) fits into the world at that place. `pending`:
/// what is about to be added besides.
[[nodiscard]] Result<void> validateSpawn(const Registry& registry, const EntityPhysics& physics,
                                         const Registry& prefab, const SpawnPrefab& spawn,
                                         const PrefabLoad& pending = {});
/// Creates the entities in index order and returns the first. The spawn is valid.
/// `standIns`, by index in the prefab or empty: a live entity of the world that takes the place of
/// one of the prefab, which is not created then.
Entity spawnPrefab(Registry& registry, EntityPhysics& physics, const Registry& prefab,
                   const SpawnPrefab& spawn, std::span<const Entity> standIns = {});

/// Removes a live entity, its body, character and joint, the messages to it, and the references of
/// Joint, IkTarget, CameraRig and CameraView to it.
void removeEntity(Registry& registry, EntityPhysics& physics, std::vector<Message>& messages,
                  Entity entity);

/// Places an entity that has a Transform at a validated one, at rest and without interpolation.
void teleportEntity(Registry& registry, EntityPhysics& physics, Entity entity,
                    const Transform& transform);

/// Whether scripts and sequences may write the Transform of `entity`: it has one, and no physics or
/// a kinematic body.
[[nodiscard]] bool placeable(const Registry& registry, Entity entity);

/// Append to a list of World, whose oldest entry goes when it is full.
void pushSound(std::vector<SoundEvent>& sounds, const SoundStart& sound);
void pushError(std::vector<ScriptError>& errors, ScriptError error);

/// Fails when a message has a bad name or value, or cannot be delivered.
[[nodiscard]] Result<void> validateMessage(const Message& message);
/// For the state hash and the session file.
void write(BinaryWriter& out, const Message& message);
void read(BinaryReader& in, Message& message);
/// Seconds to whole ticks, rounded up; fails outside [0, 3600].
[[nodiscard]] Result<std::uint64_t> delayTicks(double seconds);
/// Inserts `message` behind those of the same tick. There is room (kMaxMessages).
void queueMessage(std::vector<Message>& messages, Message message);

} // namespace kagami::runtime
