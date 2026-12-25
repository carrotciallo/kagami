// SPDX-License-Identifier: Apache-2.0
#include "camera.hpp"

#include "physics_sync.hpp"
#include "sequence.hpp"
#include "validation.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/math.hpp>
#include <kagami/renderer/renderer.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <string>
#include <utility>

namespace kagami::runtime {
namespace {

constexpr Vec3 kUp{0.0F, 1.0F, 0.0F};
constexpr Vec3 kRight{1.0F, 0.0F, 0.0F};
/// Radians: a view straight down has no upright turn.
constexpr float kMaxPitch = 1.5F;

[[nodiscard]] bool finite(const Vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

[[nodiscard]] Vec3d add(const Vec3d& a, const Vec3& b) noexcept {
    return a + Vec3d{b.x, b.y, b.z};
}

/// False for NaN.
[[nodiscard]] bool within(float v, float low, float high) noexcept {
    return v >= low && v <= high;
}

/// The part of a distance that is left after `seconds`.
[[nodiscard]] float left(float halfLife, float seconds) noexcept {
    return halfLife > 0.0F ? std::exp2(-seconds / halfLife) : 0.0F;
}

/// Turns -Z to the unit vector `forward`, upright.
[[nodiscard]] Quat facing(const Vec3& forward) noexcept {
    return quatFromAxisAngle(kUp, std::atan2(-forward.x, -forward.z)) *
           quatFromAxisAngle(kRight, std::asin(std::clamp(forward.y, -1.0F, 1.0F)));
}

struct Shot {
    Vec3d eye;
    Vec3d look; ///< The point that the camera looks at.
};

/// Where `rig` wants to be for a target at `target`.
[[nodiscard]] Shot shotOf(const CameraRig& rig, const Transform& target) {
    const auto orbit = [&rig](const Vec3d& at) -> Shot {
        const Vec3d look = add(at, rig.lookOffset);
        const Quat turn = quatFromAxisAngle(kUp, rig.yaw) * quatFromAxisAngle(kRight, -rig.pitch);
        return {.eye = add(look, rotate(turn, Vec3{0.0F, 0.0F, rig.distance})), .look = look};
    };
    switch (rig.kind) {
    case CameraRigKind::Follow: {
        const Vec3 forward = rotate(target.rotation, Vec3{0.0F, 0.0F, -1.0F});
        const Quat yaw = quatFromAxisAngle(kUp, std::atan2(-forward.x, -forward.z));
        return {.eye = add(target.position, rotate(yaw, rig.offset)),
                .look = add(target.position, rotate(yaw, rig.lookOffset))};
    }
    case CameraRigKind::Orbit:
        return orbit(target.position);
    case CameraRigKind::Diorama: {
        const Vec3d& p = target.position;
        const Vec3d& low = rig.boundsMin;
        const Vec3d& high = rig.boundsMax;
        return orbit({std::clamp(p.x, low.x, high.x), std::clamp(p.y, low.y, high.y),
                      std::clamp(p.z, low.z, high.z)});
    }
    }
    KAGAMI_ASSERT(false, "invalid CameraRigKind");
    return {};
}

/// The share of the way from `look` along `way` that a sphere of the rig's radius goes freely.
[[nodiscard]] float freeShare(const CameraRig& rig, const EntityPhysics& physics, const Vec3d& look,
                              const Vec3& way) {
    if (rig.radius == 0.0F) {
        return 1.0F;
    }
    const std::array ignore{rig.target.packed()};
    const auto hit = physics.world.castShape(
        {.type = physics::ShapeType::Sphere, .radius = rig.radius}, {.position = look}, way,
        {.groups = rig.collidesWith, .characters = false, .ignore = ignore});
    return hit && *hit ? static_cast<float>((*hit)->distance) / length(way) : 1.0F;
}

void stepRig(Registry& registry, const EntityPhysics& physics, Entity entity, float seconds) {
    CameraRig& rig = *registry.get<CameraRig>(entity);
    const auto* target = registry.get<Transform>(rig.target);
    auto* place = registry.get<Transform>(entity);
    auto* previous = registry.get<PreviousTransform>(entity);
    if (target == nullptr || place == nullptr || previous == nullptr) {
        return;
    }
    const auto* before = registry.get<PreviousTransform>(rig.target);
    const std::uint32_t teleports = before != nullptr ? before->teleports : 0;
    const bool jump = rig.settled == 0 || rig.teleports != teleports;
    rig.settled = 1;
    rig.teleports = teleports;

    const Shot shot = shotOf(rig, *target);
    rig.eye =
        jump ? shot.eye
             : lerp(shot.eye, rig.eye, static_cast<double>(left(rig.positionHalfLife, seconds)));
    const Vec3 way = toCameraRelative(rig.eye, shot.look);
    const float distance = length(way);
    if (distance < 1e-4F || !inWorld(rig.eye) || !inWorld(shot.look)) { // Looks nowhere.
        return;
    }
    const float open = freeShare(rig, physics, shot.look, way);
    rig.share = jump || open < rig.share
                    ? open
                    : std::lerp(open, rig.share, left(rig.collisionHalfLife, seconds));
    place->position = add(shot.look, way * rig.share);
    const Quat aim = facing(way * (-1.0F / distance));
    place->rotation = jump ? aim : nlerp(aim, place->rotation, left(rig.rotationHalfLife, seconds));
    if (jump) {
        *previous = {.value = *place, .teleports = previous->teleports + 1};
    }
}

/// The view of the camera entity `lens` at `place`.
[[nodiscard]] Camera seenBy(const VirtualCamera& lens, const Transform& place) {
    return {.position = place.position,
            .rotation = place.rotation,
            .verticalFov = lens.verticalFov,
            .ev100 = lens.ev100,
            .focalLength = lens.focalLength,
            .fNumber = lens.fNumber,
            .focusDistance = lens.focusDistance,
            .shutterAngle = lens.shutterAngle,
            .bladeCount = lens.bladeCount,
            .tiltShift = lens.tiltShift,
            .orthographicHeight = lens.orthographicHeight};
}

/// The active camera of the highest priority, the lowest index among equals; invalid without one.
[[nodiscard]] Entity chosen(const Registry& registry) {
    Entity best;
    std::uint32_t priority = 0;
    registry.each<const VirtualCamera, const Transform>(
        [&](Entity entity, const VirtualCamera& camera, const Transform&) {
            const bool first = !best.isValid() || camera.priority > priority ||
                               (camera.priority == priority && entity.index() < best.index());
            if (camera.active != 0 && first) {
                best = entity;
                priority = camera.priority;
            }
        });
    return best;
}

} // namespace

Result<void> validateVirtualCamera(const VirtualCamera& camera) {
    if (camera.active > 1 || !within(camera.blendSeconds, 0.0F, 60.0F)) {
        return makeError(ErrorCode::InvalidArgument,
                         "a VirtualCamera needs active 0 or 1 and blendSeconds in [0, 60]");
    }
    return validateCamera(seenBy(camera, {}));
}

Result<void> validateCameraRig(const Registry& registry, Entity self, const CameraRig& rig) {
    if (self.isValid() &&
        (registry.get<RigidBody>(self) != nullptr || registry.get<Character>(self) != nullptr)) {
        return makeError(ErrorCode::InvalidArgument, std::string(kRigOrBody));
    }
    if (rig.target.isValid() && rig.target == self) {
        return makeError(ErrorCode::InvalidArgument, "a CameraRig cannot follow its own entity");
    }
    if (rig.target.isValid() && !registry.alive(rig.target)) {
        return makeError(ErrorCode::InvalidArgument, "names an unknown entity");
    }
    const bool halfLives = std::ranges::all_of(
        std::array{rig.positionHalfLife, rig.rotationHalfLife, rig.collisionHalfLife},
        [&](float v) { return within(v, 0.0F, 60.0F); });
    const Vec3d& a = rig.boundsMin;
    const Vec3d& b = rig.boundsMax;
    if (!halfLives || !finite(rig.offset) || !finite(rig.lookOffset) || !std::isfinite(rig.yaw) ||
        !within(rig.pitch, -kMaxPitch, kMaxPitch) || !within(rig.distance, 0.0F, 1e6F) ||
        !within(rig.radius, 0.0F, 10.0F) || !within(rig.share, 0.0F, 1.0F) || !inWorld(a) ||
        !inWorld(b) || !inWorld(rig.eye) || a.x > b.x || a.y > b.y || a.z > b.z) {
        return makeError(ErrorCode::InvalidArgument,
                         "a CameraRig needs finite offsets and yaw, a pitch in [-1.5, 1.5], a "
                         "distance in [0, 1e6] m, half-lives in [0, 60] s, a radius in [0, 10] m "
                         "and boundsMin <= boundsMax");
    }
    return {};
}

float focusInReach(float distance, float focalLength, float fNumber) {
    return fNumber > 0.0F ? std::max(distance, focalLength * renderer::kMinFocusRatio) : distance;
}

Camera blend(const Camera& from, const Camera& to, double t) {
    const auto f = static_cast<float>(t);
    // Blur grows with the diameter of the aperture, and 0 stands for a pinhole.
    const auto aperture = [](float fNumber) { return fNumber > 0.0F ? 1.0F / fNumber : 0.0F; };
    const float open = std::lerp(aperture(from.fNumber), aperture(to.fNumber), f);
    const float fNumber = open > 0.0F ? 1.0F / open : 0.0F;
    const float focalLength = std::lerp(from.focalLength, to.focalLength, f);
    // No view lies between a perspective and an orthographic one: the projection changes at once.
    const float height = from.orthographicHeight > 0.0F && to.orthographicHeight > 0.0F
                             ? std::lerp(from.orthographicHeight, to.orthographicHeight, f)
                             : to.orthographicHeight;
    const float focus = 1.0F / std::lerp(1.0F / from.focusDistance, 1.0F / to.focusDistance, f);
    return {.position = lerp(from.position, to.position, t),
            .rotation = nlerp(from.rotation, to.rotation, f),
            .verticalFov = std::lerp(from.verticalFov, to.verticalFov, f),
            .ev100 = std::lerp(from.ev100, to.ev100, f),
            .focalLength = focalLength,
            .fNumber = fNumber,
            .focusDistance = focusInReach(focus, focalLength, fNumber),
            .shutterAngle = std::lerp(from.shutterAngle, to.shutterAngle, f),
            .bladeCount = to.bladeCount,
            .tiltShift = {std::lerp(from.tiltShift.x, to.tiltShift.x, f),
                          std::lerp(from.tiltShift.y, to.tiltShift.y, f)},
            .orthographicHeight = height};
}

void placeCamera(Registry& registry, const Camera& camera) {
    registry.resource<Camera>() = camera;
    registry.resource<PreviousCamera>().value = camera;
}

void startView(Registry& registry, const EntityPhysics& physics) {
    placeCamera(registry, registry.resource<Camera>());
    registry.resource<CameraView>() = {};
    stepRigs(registry, physics, 0.0F);
    stepView(registry, physics.library, 0.0F);
}

void stepRigs(Registry& registry, const EntityPhysics& physics, float seconds) {
    for (const Entity entity : registry.entities()) {
        if (registry.get<CameraRig>(entity) != nullptr) {
            stepRig(registry, physics, entity, seconds);
        }
    }
}

void stepView(Registry& registry, const SimulationLibrary* library, float seconds) {
    auto& camera = registry.resource<Camera>();
    registry.resource<PreviousCamera>().value = camera;
    auto& view = registry.resource<CameraView>();
    const std::optional<SequenceShot> shot = sequenceShot(registry, library);
    const Entity sequence = shot ? shot->sequence : Entity{};
    const Entity best = shot ? shot->camera : chosen(registry);
    if (!best.isValid()) {
        view.entity = {};
        view.sequence = {};
        return;
    }
    const auto seen = [&registry](Entity entity) {
        return seenBy(*registry.get<VirtualCamera>(entity), *registry.get<Transform>(entity));
    };
    const bool changed = best != view.entity || sequence != view.sequence;
    if (changed && (!shot || sequence != view.sequence)) {
        view.from = camera;
        view.elapsed = 0.0F;
        view.duration = registry.get<VirtualCamera>(best)->blendSeconds;
    }
    view.elapsed += seconds;
    if (shot) { // Functions of its time.
        view.elapsed = shot->elapsed;
        view.duration = shot->blend;
    }
    const auto* previous = registry.get<PreviousTransform>(best);
    const std::uint32_t teleports = previous != nullptr ? previous->teleports : 0;
    // The first view of a world has nothing to blend from.
    const bool jump = std::exchange(view.jump, 0) != 0;
    const bool cut = view.cuts == 0 || jump ||
                     (changed ? view.elapsed >= view.duration : teleports != view.teleports);
    if (cut && !shot) {
        view.duration = 0.0F;
    }
    view.entity = best;
    view.sequence = sequence;
    view.teleports = teleports;
    Camera now = seen(best);
    if (view.elapsed < view.duration) {
        const Camera from = shot && shot->before.isValid() ? seen(shot->before) : view.from;
        now = blend(from, now, smoothStep(static_cast<double>(view.elapsed / view.duration)));
    }
    if (cut) {
        ++view.cuts;
        placeCamera(registry, now);
    } else {
        camera = now;
    }
}

} // namespace kagami::runtime
