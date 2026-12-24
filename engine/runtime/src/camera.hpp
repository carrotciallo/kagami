// SPDX-License-Identifier: Apache-2.0
#pragma once

// Virtual cameras and their rigs (docs/gameplay.md §7).

#include <kagami/core/error.hpp>
#include <kagami/runtime/world.hpp>

#include <string_view>

namespace kagami::runtime {

[[nodiscard]] Result<void> validateVirtualCamera(const VirtualCamera& camera);
inline constexpr std::string_view kRigOrBody =
    "an entity with a CameraRig carries no RigidBody or Character";
/// For `self`, invalid for a new entity: `rig` names another entity of `registry` or none, and
/// `self` has no physics.
[[nodiscard]] Result<void> validateCameraRig(const Registry& registry, Entity self,
                                             const CameraRig& rig);

/// `distance`, or the nearest one that a lens with an aperture can focus on
/// (renderer::kMinFocusRatio). A pinhole (`fNumber` 0) has no focus.
[[nodiscard]] float focusInReach(float distance, float focalLength, float fNumber);

/// `from` moved `t` of the way to `to`, placement and lens.
[[nodiscard]] Camera blend(const Camera& from, const Camera& to, double t);

/// Makes `camera` the view, without interpolation from the one before.
void placeCamera(Registry& registry, const Camera& camera);

/// The view of a world that was loaded just now: places the rigs, whose `settled` is 0, and cuts to
/// what the active VirtualCamera sees, or to the Camera resource when there is none.
void startView(Registry& registry, const EntityPhysics& physics);
/// Moves every rig to its target, for one tick of `seconds`.
void stepRigs(Registry& registry, const EntityPhysics& physics, float seconds);
/// Writes what the camera of a playing Sequence, else the active VirtualCamera of the highest
/// priority sees into the Camera resource.
void stepView(Registry& registry, const SimulationLibrary* library, float seconds);

} // namespace kagami::runtime
