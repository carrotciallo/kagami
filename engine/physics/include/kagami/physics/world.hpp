// SPDX-License-Identifier: Apache-2.0
#pragma once

// Tier 1 gameplay physics (Charter §15): a Jolt world built with double precision and
// cross-platform determinism, stepped on the core job system. Jolt types stay private.
//
// Determinism and rollback: bodies and characters are addressed by ids that this module
// allocates deterministically (the lowest free index, never Jolt's own allocator), so the
// caller can store them in its snapshot, rebuild an identical world from that snapshot with
// the same ids (clear(), then addBody()/addCharacter()/setJoint() with explicit ids) and then
// restore the step-modified state with restoreState(). Configuration that is not step-modified
// (shape, friction, motion type, joint descriptions) is the caller's to rebuild; saveState() covers
// positions, velocities, sleep state, contact caches, joint impulses, character state and the body
// slot generations.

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
/// Fixed: no relative motion. Hinge: turns about the axis. Slider: moves along it. Distance: the
/// anchors stay within the limits of each other.
enum class JointKind : std::uint8_t { Fixed, Hinge, Slider, Distance };
enum class JointMotor : std::uint8_t { Off, Velocity, Position };

inline constexpr std::uint32_t kAllGroups = 0x7FFFU;
/// The largest coordinate of a body, joint or query, and the largest reach of a query, m. The broad
/// phase uses single precision and gives up at 1e15.
inline constexpr double kMaxCoordinate = 1e9;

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

/// Names a joint. The caller chooses it: joints are solved, saved and rebuilt in the order of their
/// ids, whatever order they were added in.
struct JointId {
    std::uint32_t value = kInvalidId;
    [[nodiscard]] constexpr bool isValid() const noexcept { return value != kInvalidId; }
    friend constexpr auto operator<=>(const JointId&, const JointId&) = default;
};

/// Where a joint holds a body, in the frame of BodyDesc::pose, or in world space without a body.
struct JointFrame {
    Vec3d anchor;
    Vec3 axis{0.0F, 1.0F, 0.0F};   ///< Of the hinge or slider; not zero.
    Vec3 normal{1.0F, 0.0F, 0.0F}; ///< Not parallel to `axis`: the two normals meet at angle 0.
    friend bool operator==(const JointFrame&, const JointFrame&) = default;
};

/// Holds body `a` to body `b`, or to the world when `b` is invalid. At least one body is dynamic.
/// Angles and positions are those of `a` as seen from `b`, 0 where the frames meet.
struct JointDesc {
    JointKind kind = JointKind::Fixed;
    BodyId a;
    BodyId b;
    JointFrame frameA;
    JointFrame frameB;
    /// Radians within ±π (hinge) or meters. A hinge or slider with min > max is free, else
    /// min <= 0 <= max and min < max. A distance joint needs 0 <= min <= max.
    float limitMin = 1.0F;
    float limitMax = 0.0F;
    JointMotor motor = JointMotor::Off; ///< Hinge and slider only.
    float motorTarget = 0.0F;           ///< rad/s or m/s; rad or m, clamped to the limits.
    float motorLimit = 0.0F;            ///< The largest torque (N·m) or force (N) of the motor.
    /// Of the spring of the position motor (> 0) and of the limits of a distance joint (0: rigid).
    float frequency = 0.0F; ///< Hz.
    float damping = 1.0F;   ///< Ratio; 1 is critical.
    bool collideConnected = false;
    friend bool operator==(const JointDesc&, const JointDesc&) = default;
};

/// Kinematic capsule character (Jolt CharacterVirtual). `position` is the capsule's feet. It has a
/// kinematic body of the same shape, through which bodies, sensors, queries and other characters
/// meet it. Characters block each other and do not push.
struct CharacterDesc {
    float radius = 0.3F;
    float halfHeight = 0.6F;
    float maxSlope = 0.7853982F; ///< Radians (45°).
    CollisionGroups collision;
    Pose pose;
    std::uint64_t user = 0; ///< Of its body, like `reportContacts`; see BodyDesc.
    bool reportContacts = false;
};

/// Per-tick character control: desired horizontal velocity and a jump speed (0 = no jump).
struct CharacterMove {
    CharacterId id;
    Vec3 velocity;
    float jumpSpeed = 0.0F;
    /// Turns the character upright towards this direction (its -Z), of which Y is ignored. Zero
    /// keeps the rotation.
    Vec3 facing;
    /// Asks for a capsule of this size with the same feet; 0 for that of the CharacterDesc. A
    /// character without room to grow stays as it is.
    float halfHeight = 0.0F;
};

enum class GroundState : std::uint8_t {
    OnGround,
    OnSteepGround, ///< Steeper than CharacterDesc::maxSlope: it slides.
    NotSupported,  ///< It touches something that does not carry it.
    InAir,
};

struct CharacterState {
    /// What the last step tried to move at, gravity included, whether or not something was in the
    /// way.
    Vec3 velocity;
    float halfHeight = 0.0F; ///< Of the capsule now.
    GroundState ground = GroundState::InAir;
    BodyId groundBody;   ///< What it touches below; invalid when nothing, or since removed.
    Vec3 groundNormal;   ///< Unit, or zero without a ground.
    Guid groundMaterial; ///< Surface::material there, or null.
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
    /// acted on the bodies; a character counts as 70 kg. Good for sounds and damage thresholds,
    /// not for measuring forces.
    float impulse = 0.0F;
    Guid materialA; ///< Surface::material at the contact.
    Guid materialB;
    friend bool operator==(const ContactEvent&, const ContactEvent&) = default;
};

/// The bodies that a query sees.
struct QueryFilter {
    std::uint32_t groups = kAllGroups;     ///< Only bodies in one of these groups.
    bool sensors = false;                  ///< Also sensors.
    bool characters = true;                ///< Also the bodies of characters.
    std::span<const std::uint64_t> ignore; ///< Not the bodies of these BodyDesc::user.
};

/// Where a ray or a moving shape meets a body.
struct QueryHit {
    BodyId body;
    std::uint64_t user = 0; ///< BodyDesc::user of the body.
    Vec3d position;
    Vec3 normal;           ///< Unit, out of the body.
    double distance = 0.0; ///< Along the ray or displacement, m; 0 when it starts inside.
    Guid material;         ///< Surface::material there, or null.
    friend bool operator==(const QueryHit&, const QueryHit&) = default;
};

/// The surface of bodies as triangles, counterclockwise seen from outside.
struct Triangles {
    struct Part {
        std::uint32_t firstVertex = 0;
        std::uint32_t vertexCount = 0; ///< Three per triangle.
        bool convex = false;           ///< Closed and convex, and all of it; else a part of a mesh.
    };
    std::vector<Vec3> vertices; ///< Relative to the origin that the caller chose.
    std::vector<Part> parts;
};

struct Bounds {
    Vec3d min;
    Vec3d max;
};

struct WorldDesc {
    std::uint32_t maxBodies = 16384;
    std::uint32_t maxCharacters = 256;
    /// 0 derives from maxBodies (max(4 * maxBodies, 1024) pairs, max(2 * maxBodies, 512)
    /// contact constraints).
    std::uint32_t maxBodyPairs = 0;
    std::uint32_t maxContactConstraints = 0;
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
    /// Removes a body and its joints, and wakes the sleeping bodies around it, in id order.
    void removeBody(BodyId id);
    [[nodiscard]] BodyState bodyState(BodyId id) const;
    /// Places a body, clears its velocities and contact cache, and wakes the sleeping bodies
    /// around its old and new place, in id order.
    void teleport(BodyId id, const Pose& pose);
    /// Drives a kinematic body to `target` over the next step of `seconds`.
    void moveKinematic(BodyId id, const Pose& target, float seconds);
    /// Pushes a dynamic body by `impulse` (N·s) at the world position `point`, or at its center of
    /// mass, and wakes it.
    void addImpulse(BodyId id, const Vec3& impulse, const std::optional<Vec3d>& point = {});

    /// Applies a world-space angular impulse (N·m·s) to a dynamic body.
    void addAngularImpulse(BodyId id, const Vec3& impulse);
    /// Rotates a dynamic body and both its velocity vectors by the same world-space delta.
    void rotateBody(BodyId id, const Quat& delta);

    /// Adds the joint named `id`, or gives it a new description, and wakes its bodies; does
    /// nothing when the description is the same. The solver keeps what it learned of a joint when
    /// only motor fields change.
    void setJoint(JointId id, const JointDesc& desc);
    /// Removes the joint named `id`, if there is one, and wakes its bodies.
    void removeJoint(JointId id);

    /// Adds a character under `id` and its body under `body`, or under the lowest free ones when
    /// invalid.
    [[nodiscard]] Result<CharacterId> addCharacter(const CharacterDesc& desc, CharacterId id = {},
                                                   BodyId body = {});
    /// Gives a character another description. It keeps its place, velocity and, if a move asked for
    /// another height than that of its description, that height; `pose` is ignored. Its body gets
    /// another id.
    void replaceCharacter(CharacterId id, const CharacterDesc& desc);
    /// Like removeBody() for the character and its body.
    void removeCharacter(CharacterId id);
    [[nodiscard]] Pose characterPose(CharacterId id) const;
    [[nodiscard]] CharacterState characterState(CharacterId id) const;
    /// The body of a character. It is only for bodyState(), queries and contact events: the
    /// character moves and removes it.
    [[nodiscard]] BodyId characterBody(CharacterId id) const;
    /// Places a character at rest, and wakes the sleeping bodies around its old and new place.
    void teleportCharacter(CharacterId id, const Pose& pose);

    /// One fixed step: every character in id order (with its entry of `moves`, or no input),
    /// then the bodies. Characters touching a body removed or placed since the last step first
    /// refresh their contacts and ground state. Fails if Jolt overflows its body-pair, contact
    /// constraint or manifold cache limits.
    [[nodiscard]] Result<void> step(float seconds, std::span<const CharacterMove> moves);

    /// The contacts of the last step between pairs with a sensor or a body that reports contacts,
    /// sorted by (a, b). A pair that fell asleep touching keeps touching. Edits since the step do
    /// not change them. Valid until the next step(), clear() or restoreState().
    [[nodiscard]] std::span<const ContactEvent> contacts() const noexcept;

    // Queries read the state after the last step or edit and allocate nothing. Their results depend
    // on that state only, not on how the world came to it. A hit counts once per body: the nearest,
    // of equally near ones the first part of the shape. Both sides of a mesh are hit.

    /// The nearest body within `maxDistance` meters from `origin` along unit `direction`; of
    /// equally near ones that with the lowest user. Fails unless `direction` is a unit vector and
    /// `origin` and `maxDistance` are within kMaxCoordinate.
    [[nodiscard]] Result<std::optional<QueryHit>> castRay(const Vec3d& origin,
                                                          const Vec3& direction, double maxDistance,
                                                          const QueryFilter& filter = {}) const;
    /// All bodies along the ray, sorted by distance, then user. Writes the first ones that fit in
    /// `hits` and returns how many there are.
    [[nodiscard]] Result<std::uint32_t> castRayAll(const Vec3d& origin, const Vec3& direction,
                                                   double maxDistance, const QueryFilter& filter,
                                                   std::span<QueryHit> hits) const;
    /// The nearest body that `shape` meets on the way from `start` along `displacement`, as in
    /// castRay(). Fails for a Collider shape, sizes that are not positive, a rotation that is
    /// not a unit quaternion, or values beyond kMaxCoordinate.
    [[nodiscard]] Result<std::optional<QueryHit>> castShape(const ShapeDesc& shape,
                                                            const Pose& start,
                                                            const Vec3& displacement,
                                                            const QueryFilter& filter = {}) const;
    /// Like castRayAll().
    [[nodiscard]] Result<std::uint32_t> castShapeAll(const ShapeDesc& shape, const Pose& start,
                                                     const Vec3& displacement,
                                                     const QueryFilter& filter,
                                                     std::span<QueryHit> hits) const;
    /// The bodies whose shapes `shape` at `pose` penetrates deeper than `tolerance` meters. Writes
    /// the lowest of their users that fit in `users`, in ascending order, and returns how many
    /// there are. Two triangle meshes never overlap: they have no inside. Fails like castShape() or
    /// for a negative tolerance, but takes colliders.
    [[nodiscard]] Result<std::uint32_t> overlapShape(const ShapeDesc& shape, const Pose& pose,
                                                     float tolerance, const QueryFilter& filter,
                                                     std::span<std::uint64_t> users) const;

    [[nodiscard]] Bounds bodyBounds(BodyId id) const;
    /// Appends the parts of a body near `box`, relative to `origin`. Thread-safe between edits, and
    /// a function of the shape and pose.
    void appendTriangles(BodyId id, const Bounds& box, const Vec3d& origin, Triangles& out) const;

    /// Removes every body, joint and character and resets the slot generations (before a rebuild).
    void clear();

    /// The body ids, the character ids and their capsule sizes, the fresh (added or placed since
    /// the last step) body ids, the body slot generations, the contact events, the joint
    /// ids, then the step-modified state of bodies, joints and characters in id order.
    void saveState(BinaryWriter& out) const;
    /// Fails, before changing anything, when the saved ids or live body generations differ from
    /// this world's, or the id lists are malformed. The Jolt stream inside is trusted
    /// (saveState() output of the same binary): damage to it is reported where Jolt notices,
    /// possibly after part of the state was restored.
    [[nodiscard]] Result<void> restoreState(std::span<const std::byte> bytes);

    /// Includes the bodies of characters.
    [[nodiscard]] std::uint32_t bodyCount() const noexcept;
    [[nodiscard]] std::uint32_t characterCount() const noexcept;
    [[nodiscard]] std::uint32_t jointCount() const noexcept;

    struct Impl;

private:
    explicit World(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::physics
