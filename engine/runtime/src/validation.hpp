// SPDX-License-Identifier: Apache-2.0
#pragma once

// Component validation shared by commands (the MCP boundary) and script writes.

#include <kagami/core/error.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/ecs.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace kagami::runtime {

/// A placement within physics::kMaxCoordinate with positive scale; the rotation is renormalized.
[[nodiscard]] Result<Transform> validated(const Transform& transform);
[[nodiscard]] Result<void> validateLight(const Light& light);
/// At most one Sun light per world (docs/rendering.md §3.4): `light`, about to be written to
/// `self` (invalid for a new entity), may be a Sun only if no other entity holds one.
[[nodiscard]] Result<void> validateSun(const Registry& registry, Entity self, const Light& light);
/// The component rules of spawn, for one entity of a loaded registry; errors name the component.
[[nodiscard]] Result<void> validateEntity(const Registry& registry, Entity entity);
/// A registry from outside the command path (scene file, cooked scene, snapshot): its resources,
/// every entity (validateEntity) and at most one Sun.
[[nodiscard]] Result<void> validateLoaded(const Registry& registry);
/// The view, lens and shutter ranges, at the scene boundary and SetCamera.
[[nodiscard]] Result<void> validateCamera(const Camera& camera);
[[nodiscard]] Result<void> validateSpin(const Spin& spin);
/// Every value is finite.
[[nodiscard]] Result<void> validateScriptState(const ScriptState& state);
/// Spin rotates the Transform but never the physics pose, so it needs an entity without physics
/// or a kinematic body (synced to Jolt every tick).
[[nodiscard]] Result<void> validateSpinBody(const RigidBody* body, const Character* character);
/// Bounds the particle count of one emitter (rate * lifetime).
inline constexpr float kMaxParticlesPerEmitter = 4096.0F;
[[nodiscard]] Result<void> validateParticleEmitter(const ParticleEmitter& emitter);
inline constexpr std::uint32_t kMaxFlurryCount = 1024;
[[nodiscard]] Result<void> validateFlurry(const Flurry& flurry);
/// Decals per world: the renderer's flat list (docs/rendering.md §14).
inline constexpr std::size_t kMaxDecals = 64;
[[nodiscard]] Result<void> validateDecal(const Decal& decal);
/// Mirrors per world: gpu::kMaxMirrors (docs/rendering.md §4.7).
inline constexpr std::size_t kMaxMirrors = 16;
[[nodiscard]] Result<void> validateMirror(const Mirror& mirror);
/// Fog volumes per world: the renderer's flat list (docs/rendering.md §4.5).
inline constexpr std::size_t kMaxFogVolumes = 32;
[[nodiscard]] Result<void> validateFogVolume(const FogVolume& volume);
/// At most kMaxDecals, kMaxMirrors and kMaxFogVolumes.
[[nodiscard]] Result<void> validateCounts(std::size_t decals, std::size_t mirrors,
                                          std::size_t fogVolumes);
template <typename T>
[[nodiscard]] std::size_t countOf(const Registry& registry) {
    return static_cast<std::size_t>(std::ranges::count_if(
        registry.entities(), [&](Entity e) { return registry.get<T>(e) != nullptr; }));
}
/// `animator` with a valid clip name, time and speed. Its previousTime becomes its time when the
/// clip or the time differ from `current` (null: a new component), else that of `current`.
[[nodiscard]] Result<Animator> validated(const Animator& animator, const Animator* current);
/// `target` names an entity of `registry` or none.
[[nodiscard]] Result<void> validateIkTarget(const Registry& registry, const IkTarget& target);
[[nodiscard]] Result<void> validateFootIk(const FootIk& feet);
/// Linear, and metres.
inline constexpr float kMaxSoundGain = 16.0F;
inline constexpr float kMinSoundDistance = 0.01F;
inline constexpr float kMaxSoundDistance = 1.0e4F;
[[nodiscard]] Result<void> validateAudioSource(const AudioSource& source);
[[nodiscard]] Result<void> validateAudioMix(const AudioMix& mix);
/// Whether `name` fits Music::state.
[[nodiscard]] bool validMusicState(std::string_view name) noexcept;
/// Keys are not 0, and no two of `keys` are equal.
[[nodiscard]] Result<void> validateKeys(std::vector<std::uint32_t> keys);
/// Fog and Environment have no command of their own: only the scene boundary validates them.
[[nodiscard]] Result<void> validateFog(const Fog& fog);
[[nodiscard]] Result<void> validateEnvironment(const Environment& environment);

} // namespace kagami::runtime
