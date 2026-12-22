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
// sleep state, contact caches, character state and the body slot generations.

#include <kagami/core/binary_io.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/math.hpp>
#include <kagami/physics/collider.hpp>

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
enum class ShapeType : std::uint8_t { Box, Sphere, Capsule, Collider };
/// A Sensor reports contacts and pushes nothing.
enum class Role : std::uint8_t { Solid, Sensor };
/// Linear sweeps the body along its motion, so that it cannot pass through thin geometry.
enum class Sweep : std::uint8_t { Discrete, Linear };

inline constexpr std::uint32_t kAllGroups = 0x7FFFU;

/// Two bodies collide when each one's `groups` intersect the other's `collidesWith`. Only bits of
/// kAllGroups.
struct CollisionGroups {
    std::uint32_t groups = 1;
    std::uint32_t collidesWith = kAllGroups;
};

/// Collision shape in meters, centered on `offset` in the body frame; a collider keeps its own
/// origin there. Capsules are Y-aligned.
struct ShapeDesc {
    ShapeType type = ShapeType::Box;
    Vec3 halfExtents{0.5F, 0.5F, 0.5F}; ///< Box.
    float radius = 0.5F;                ///< Sphere and capsule.
    float halfHeight = 0.5F;            ///< Capsule: half length of the cylinder part.
    const Collider* collider = nullptr; ///< Collider: not null; read while the shape is created.
    Vec3 scale{1.0F, 1.0F, 1.0F};       ///< Collider: positive, applied before `rotation`.
    Vec3 offset;
    Quat rotation; ///< Unit; turns the shape in the body frame.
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
    Surface surface;
    float density = 1000.0F; ///< kg/m³; dynamic bodies only.
    CollisionGroups collision;
    Role role = Role::Solid;       ///< A Sensor is static or kinematic.
    Sweep sweep = Sweep::Discrete; ///< Linear: dynamic solid bodies only.
    float linearDamping = 0.05F;   ///< 1/s; dynamic bodies only, like the rest.
    float angularDamping = 0.05F;
    float gravityFactor = 1.0F;
    /// Bits 0-2 lock translation along world X, Y and Z, bits 3-5 rotation about them. Not all.
    std::uint32_t lockedAxes = 0;
    /// Contact events of this body name it by `user`, which is unique among the bodies of a world.
    /// A sensor always reports its contacts; a solid body does when `reportContacts` is set.
    std::uint64_t user = 0;
    bool reportContacts = false;
};

struct BodyState {
    Pose pose;
    Vec3 linearVelocity;
    Vec3 angularVelocity;
};

inline constexpr std::uint32_t kInvalidId = 0xFFFFFFFFU;

/// A body slot and its generation. Freeing a slot advances its generation (mod 256), so an id
/// kept past removeBody() never names a later body in the same slot.
struct BodyId {
    std::uint32_t value = kInvalidId; ///< Slot index.
    std::uint8_t generation = 0;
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
    CollisionGroups collision;
    Pose pose;
};

/// Per-tick character control: desired horizontal velocity and a jump speed (0 = no jump).
struct CharacterMove {
    CharacterId id;
    Vec3 velocity;
    float jumpSpeed = 0.0F;
};

/// Enter: the pair did not touch in the step before. Stay: it still touches. Exit: it no longer
/// does, or one of its bodies was removed.
enum class ContactPhase : std::uint8_t { Enter, Stay, Exit };

/// The contact of two bodies in one step, however many of their parts touch.
struct ContactEvent {
    std::uint64_t a = 0; ///< BodyDesc::user, a < b.
    std::uint64_t b = 0;
    BodyId bodyA; ///< The bodies when they last touched.
    BodyId bodyB;
    ContactPhase phase = ContactPhase::Enter;
    bool sensor = false; ///< Either body is a sensor.
    // Of the deepest contact; zero and null for Exit.
    Vec3d point; ///< Center of the contact area.
    Vec3 normal; ///< Unit, from a to b.
    /// Enter of solid bodies: the impact along `normal`, N·s, estimated as if no other contact
    /// acted on the bodies. Good for sounds and damage thresholds, not for measuring forces.
    float impulse = 0.0F;
    Guid materialA; ///< Surface::material at the contact.
    Guid materialB;
    friend bool operator==(const ContactEvent&, const ContactEvent&) = default;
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

    /// Adds a body under `id` (its slot must be free), or under the lowest free slot and that
    /// slot's current generation when `id` is invalid. A static body wakes the sleeping bodies
    /// it overlaps.
    [[nodiscard]] Result<BodyId> addBody(const BodyDesc& desc, BodyId id = {});
    /// Removes a body and wakes the sleeping bodies around it, in id order.
    void removeBody(BodyId id);
    [[nodiscard]] BodyState bodyState(BodyId id) const;
    /// Places a body, clears its velocities and contact cache, and wakes the sleeping bodies
    /// around its old and new place, in id order.
    void teleport(BodyId id, const Pose& pose);
    /// Drives a kinematic body to `target` over the next step of `seconds`.
    void moveKinematic(BodyId id, const Pose& target, float seconds);

    [[nodiscard]] Result<CharacterId> addCharacter(const CharacterDesc& desc, CharacterId id = {});
    void removeCharacter(CharacterId id);
    [[nodiscard]] Pose characterPose(CharacterId id) const;
    void teleportCharacter(CharacterId id, const Pose& pose);

    /// One fixed step: every character in id order (with its entry of `moves`, or no input),
    /// then the bodies. Characters touching a body removed or placed since the last step first
    /// refresh their contacts and ground state.
    void step(float seconds, std::span<const CharacterMove> moves);

    /// The contacts of the last step between pairs with a sensor or a body that reports contacts,
    /// sorted by (a, b). A pair that fell asleep touching keeps touching. Edits since the step do
    /// not change them. Valid until the next step(), clear() or restoreState().
    [[nodiscard]] std::span<const ContactEvent> contacts() const noexcept;

    // Queries read the state after the last step or edit; characters are not bodies and are
    // never reported, nor are sensors.

    /// The closest body not in `ignore` hit within `maxDistance` meters from `origin` along
    /// unit `direction`. Fails unless `origin` is finite, `direction` a unit vector and
    /// `maxDistance` finite and non-negative.
    [[nodiscard]] Result<std::optional<RayHit>> castRay(const Vec3d& origin, const Vec3& direction,
                                                        double maxDistance,
                                                        std::span<const BodyId> ignore = {}) const;
    /// Bodies whose shapes `shape` at `pose` penetrates deeper than `tolerance` meters, in
    /// ascending id order, excluding `ignore`. Two triangle meshes never overlap: they have no
    /// inside. Fails when `shape` is invalid.
    [[nodiscard]] Result<std::vector<BodyId>> overlaps(const ShapeDesc& shape, const Pose& pose,
                                                       float tolerance,
                                                       std::span<const BodyId> ignore = {}) const;

    /// Removes every body and character and resets the slot generations (before a rebuild).
    void clear();

    /// The body, character and fresh (added or placed since the last step) body ids, the body
    /// slot generations, the contact events, then the step-modified state of bodies and characters
    /// in id order.
    void saveState(BinaryWriter& out) const;
    /// Fails, before changing anything, when the saved ids or live body generations differ from
    /// this world's, or the id lists are malformed. The Jolt stream inside is trusted
    /// (saveState() output of the same binary): damage to it is reported where Jolt notices,
    /// possibly after part of the state was restored.
    [[nodiscard]] Result<void> restoreState(std::span<const std::byte> bytes);

    [[nodiscard]] std::uint32_t bodyCount() const noexcept;
    [[nodiscard]] std::uint32_t characterCount() const noexcept;

    struct Impl;

private:
    explicit World(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::physics
