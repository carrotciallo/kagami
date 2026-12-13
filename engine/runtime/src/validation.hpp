// SPDX-License-Identifier: Apache-2.0
#pragma once

// Component validation shared by commands (the MCP boundary) and script writes.

#include <kagami/core/error.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/ecs.hpp>

namespace kagami::runtime {

/// A finite placement with positive scale; the rotation is renormalized.
[[nodiscard]] Result<Transform> validated(const Transform& transform);
[[nodiscard]] Result<void> validateLight(const Light& light);
/// At most one Sun light per world (docs/rendering.md §3.4): `light`, about to be written to
/// `self` (invalid for a new entity), may be a Sun only if no other entity holds one.
[[nodiscard]] Result<void> validateSun(const Registry& registry, Entity self, const Light& light);
/// Every Light of a loaded registry, and at most one Sun among them.
[[nodiscard]] Result<void> validateLights(const Registry& registry);
/// The view, lens and shutter ranges, at the scene boundary and SetCamera.
[[nodiscard]] Result<void> validateCamera(const Camera& camera);
[[nodiscard]] Result<void> validateSpin(const Spin& spin);
/// Bounds the particle count of one emitter (rate * lifetime).
inline constexpr float kMaxParticlesPerEmitter = 4096.0F;
[[nodiscard]] Result<void> validateParticleEmitter(const ParticleEmitter& emitter);
/// The scene boundary validates resources this way: Fog has no command of its own.
[[nodiscard]] Result<void> validateFog(const Fog& fog);

} // namespace kagami::runtime
