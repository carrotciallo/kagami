// SPDX-License-Identifier: Apache-2.0
#pragma once

// Tier 1 gameplay physics (Charter §15): a Jolt world built with double precision and
// cross-platform determinism, stepped on the core job system. Jolt types stay private.
//
// Determinism and rollback: bodies and characters are addressed by ids that this module
// allocates deterministically (the lowest free index, never Jolt's own allocator), so the
// caller can store them in its snapshot, rebuild an identical world from that snapshot with
// the same ids (clear(), then addBody()/addCharacter() with explicit ids) and then restore the
// step-modified state with restoreState(). Configuration that is not step-modified (shape,
// friction, motion type) is the caller's to rebuild; saveState() covers positions, velocities,
// sleep state, contact caches and character state.

#include <kagami/core/binary_io.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>

#include <compare>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace kagami {
class JobSystem;
} // namespace kagami

namespace kagami::physics {

enum class Motion : std::uint8_t { Static, Kinematic, Dynamic };
enum class ShapeType : std::uint8_t { Box, Sphere, Capsule };

/// Collision shape in meters, centered on the body origin. Capsules are Y-aligned.
struct ShapeDesc {
    ShapeType type = ShapeType::Box;
    Vec3 halfExtents{0.5F, 0.5F, 0.5F}; ///< Box.
    float radius = 0.5F;                ///< Sphere and capsule.
    float halfHeight = 0.5F;            ///< Capsule: half length of the cylinder part.
};

struct Pose {
    Vec3d position;
    Quat rotation;
};

struct BodyDesc {
    ShapeDesc shape;
    Motion motion = Motion::Dynamic;
    Pose pose;
    Vec3 linearVelocity;
    Vec3 angularVelocity;
    float friction = 0.5F;
    float restitution = 0.0F;
    float density = 1000.0F; ///< kg/m³; dynamic bodies only.
};

struct BodyState {
    Pose pose;
    Vec3 linearVelocity;
    Vec3 angularVelocity;
};

inline constexpr std::uint32_t kInvalidId = 0xFFFFFFFFU;

struct BodyId {
    std::uint32_t value = kInvalidId;
    [[nodiscard]] constexpr bool isValid() const noexcept { return value != kInvalidId; }
    friend constexpr auto operator<=>(const BodyId&, const BodyId&) = default;
};

struct CharacterId {
    std::uint32_t value = kInvalidId;
    [[nodiscard]] constexpr bool isValid() const noexcept { return value != kInvalidId; }
    friend constexpr auto operator<=>(const CharacterId&, const CharacterId&) = default;
};

/// Kinematic capsule character (Jolt CharacterVirtual). `position` is the capsule's feet.
struct CharacterDesc {
    float radius = 0.3F;
    float halfHeight = 0.6F;
    float maxSlope = 0.7853982F; ///< Radians (45°).
    Pose pose;
};

/// Per-tick character control: desired horizontal velocity and a jump speed (0 = no jump).
struct CharacterMove {
    CharacterId id;
    Vec3 velocity;
    float jumpSpeed = 0.0F;
};

/// Closest body surface along a ray.
struct RayHit {
    BodyId body;
    Vec3d position;
    Vec3 normal; ///< Outward unit surface normal at the hit.
    double distance = 0.0;
};

struct WorldDesc {
    std::uint32_t maxBodies = 16384;
    std::uint32_t maxCharacters = 256;
    Vec3 gravity{0.0F, -9.81F, 0.0F};
};

class World {
public:
    /// `jobs` may be null (single-threaded stepping).
    [[nodiscard]] static Result<World> create(const WorldDesc& desc, JobSystem* jobs);

    World(World&& other) noexcept;
    World& operator=(World&& other) noexcept;
    World(const World&) = delete;
    World& operator=(const World&) = delete;
    ~World();

    /// Adds a body under `id`, or under the lowest free id when `id` is invalid.
    [[nodiscard]] Result<BodyId> addBody(const BodyDesc& desc, BodyId id = {});
    void removeBody(BodyId id);
    [[nodiscard]] BodyState bodyState(BodyId id) const;
    /// Places a body and clears its velocities.
    void teleport(BodyId id, const Pose& pose);
    /// Drives a kinematic body to `target` over the next step of `seconds`.
    void moveKinematic(BodyId id, const Pose& target, float seconds);

    [[nodiscard]] Result<CharacterId> addCharacter(const CharacterDesc& desc, CharacterId id = {});
    void removeCharacter(CharacterId id);
    [[nodiscard]] Pose characterPose(CharacterId id) const;
    void teleportCharacter(CharacterId id, const Pose& pose);

    /// One fixed step: every character in id order (with its entry of `moves`, or no input),
    /// then the bodies.
    void step(float seconds, std::span<const CharacterMove> moves);

    // Queries read the state after the last step or edit; characters are not bodies and are
    // never reported.

    /// The closest body not in `ignore` hit within `maxDistance` meters from `origin` along
    /// unit `direction`.
    [[nodiscard]] std::optional<RayHit> castRay(const Vec3d& origin, const Vec3& direction,
                                                double maxDistance,
                                                std::span<const BodyId> ignore = {}) const;
    /// Bodies whose shapes `shape` at `pose` penetrates deeper than `tolerance` meters, in
    /// ascending id order, excluding `ignore`. Fails when `shape` is invalid.
    [[nodiscard]] Result<std::vector<BodyId>> overlaps(const ShapeDesc& shape, const Pose& pose,
                                                       float tolerance,
                                                       std::span<const BodyId> ignore = {}) const;

    /// Removes every body and character (before a rebuild).
    void clear();

    /// The body and character ids, then the step-modified state of bodies and characters in id
    /// order.
    void saveState(BinaryWriter& out) const;
    /// Fails, before changing anything, when the saved ids differ from this world's. The Jolt
    /// stream inside is trusted (saveState() output of the same binary): damage to it is
    /// reported where Jolt notices, possibly after part of the state was restored.
    [[nodiscard]] Result<void> restoreState(std::span<const std::byte> bytes);

    [[nodiscard]] std::uint32_t bodyCount() const noexcept;
    [[nodiscard]] std::uint32_t characterCount() const noexcept;

    struct Impl;

private:
    explicit World(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::physics
