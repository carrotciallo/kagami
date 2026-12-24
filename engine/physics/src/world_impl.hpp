// SPDX-License-Identifier: Apache-2.0
#pragma once
// World::Impl, Collider::Impl and the Jolt conversions shared by the sources of this module.
#include "contacts.hpp"
#include "job_adapter.hpp"
#include "jolt.hpp"
#include "layers.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/physics/collider.hpp>
#include <kagami/physics/world.hpp>

#include <algorithm>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace kagami::physics {

/// Registers Jolt's allocator, factory, hooks and types once per process.
void initializeJolt();

/// Jolt's default density, which cooked hulls keep.
inline constexpr float kColliderDensity = 1000.0F;
inline constexpr JPH::uint kMinBodyPairs = 1024;
inline constexpr JPH::uint kMinContactConstraints = 512;
inline constexpr JPH::uint kBodyPairsPerBody = 4;
inline constexpr JPH::uint kContactConstraintsPerBody = 2;
inline constexpr JPH::uint kMaxJobs = 2048;
inline constexpr JPH::uint kMaxBarriers = 8;
inline constexpr std::size_t kMinTempBytes = std::size_t{1} * 1024 * 1024;
inline constexpr std::size_t kTempBytesPerBody = 1024;

[[nodiscard]] inline JPH::uint resolvedMaxBodyPairs(const WorldDesc& desc) noexcept {
    if (desc.maxBodyPairs != 0) {
        return desc.maxBodyPairs;
    }
    const std::uint64_t scaled = std::uint64_t{desc.maxBodies} * kBodyPairsPerBody;
    return static_cast<JPH::uint>(
        std::min<std::uint64_t>(std::max<std::uint64_t>(scaled, kMinBodyPairs),
                                JPH::ContactConstraintManager::cMaxBodyPairsLimit));
}

[[nodiscard]] inline JPH::uint resolvedMaxContactConstraints(const WorldDesc& desc) noexcept {
    if (desc.maxContactConstraints != 0) {
        return desc.maxContactConstraints;
    }
    const std::uint64_t scaled = std::uint64_t{desc.maxBodies} * kContactConstraintsPerBody;
    return static_cast<JPH::uint>(
        std::min<std::uint64_t>(std::max<std::uint64_t>(scaled, kMinContactConstraints),
                                JPH::ContactConstraintManager::cMaxContactConstraintsLimit));
}

[[nodiscard]] inline JPH::uint resolvedTempBytes(const WorldDesc& desc) noexcept {
    const std::uint64_t scaled = std::uint64_t{desc.maxBodies} * kTempBytesPerBody;
    const std::uint64_t clamped =
        std::clamp<std::uint64_t>(scaled, kMinTempBytes, std::uint64_t{128} * 1024 * 1024);
    return static_cast<JPH::uint>(clamped);
}

[[nodiscard]] inline JPH::RVec3 toJolt(const Vec3d& v) {
    return {v.x, v.y, v.z};
}
[[nodiscard]] inline JPH::Vec3 toJolt(const Vec3& v) {
    return {v.x, v.y, v.z};
}
[[nodiscard]] inline JPH::Quat toJolt(const Quat& q) {
    return {q.x, q.y, q.z, q.w};
}
[[nodiscard]] inline Vec3d fromJolt(JPH::RVec3Arg v) {
    return {v.GetX(), v.GetY(), v.GetZ()};
}
[[nodiscard]] inline Vec3 fromJolt(JPH::Vec3Arg v) {
    return {v.GetX(), v.GetY(), v.GetZ()};
}
[[nodiscard]] inline Quat fromJolt(JPH::QuatArg q) {
    return {q.GetX(), q.GetY(), q.GetZ(), q.GetW()};
}
[[nodiscard]] inline BodyId fromJolt(const JPH::BodyID& id) {
    return {.value = id.GetIndex(), .generation = id.GetSequenceNumber()};
}

[[nodiscard]] inline Result<JPH::RefConst<JPH::Shape>>
shapeOrError(const JPH::ShapeSettings::ShapeResult& result) {
    if (result.HasError()) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("invalid collision shape: {}", result.GetError()));
    }
    return JPH::RefConst<JPH::Shape>(result.Get());
}

/// The surface of a collider's material slot, or none: the body's own friction and restitution.
class SurfaceMaterial final : public JPH::PhysicsMaterial {
public:
    explicit SurfaceMaterial(const std::optional<Surface>& value) : surface(value) {}
    std::optional<Surface> surface;
};

/// The surface of the material slot at `subShape`, or none: the body's own surface applies.
[[nodiscard]] inline std::optional<Surface> slotSurface(const JPH::Body& body,
                                                        const JPH::SubShapeID& subShape) {
    const JPH::PhysicsMaterial* material = body.GetShape()->GetMaterial(subShape);
    if (material == JPH::PhysicsMaterial::sDefault.GetPtr()) {
        return std::nullopt;
    }
    // Every other material comes from Collider::load().
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast): no RTTI in engine code.
    return static_cast<const SurfaceMaterial*>(material)->surface;
}

struct Collider::Impl {
    JPH::RefConst<JPH::Shape> shape;
};

/// The shape of `desc`, moved, turned and, for a collider, scaled. `density` (kg/m³) sets the mass
/// of primitives; a cooked shape has a fixed density of kColliderDensity.
[[nodiscard]] Result<JPH::RefConst<JPH::Shape>> createShape(const ShapeDesc& desc, float density);

[[nodiscard]] inline JPH::EMotionType toJolt(Motion motion) {
    switch (motion) {
    case Motion::Static:
        return JPH::EMotionType::Static;
    case Motion::Kinematic:
        return JPH::EMotionType::Kinematic;
    case Motion::Dynamic:
        return JPH::EMotionType::Dynamic;
    }
    KAGAMI_ASSERT(false, "invalid Motion");
    return JPH::EMotionType::Static;
}

/// Lowest unused slot of `used`, which grows up to `capacity`; kInvalidId when full.
[[nodiscard]] inline std::uint32_t lowestFree(const std::vector<bool>& used,
                                              std::uint32_t capacity) {
    const auto it = std::ranges::find(used, false);
    const auto index = static_cast<std::uint32_t>(it - used.begin());
    return index < capacity ? index : kInvalidId;
}

inline void markUsed(std::vector<bool>& used, std::uint32_t index, bool value) {
    if (used.size() <= index) {
        used.resize(std::size_t{index} + 1, false);
    }
    used[index] = value;
}

struct Character {
    JPH::Ref<JPH::CharacterVirtual> controller; ///< Null when the id is free.
    CharacterDesc desc;                         ///< `pose` is not kept up to date.
    float halfHeight = 0.0F;                    ///< Now; step state.
    BodyId body;                                ///< The controller's inner body.

    /// The object layer of the inner body, with which the controller looks for contacts.
    [[nodiscard]] JPH::ObjectLayer layer() const { return layers::make(desc.collision, true); }
};

struct Joint {
    JointId id;
    JointDesc desc;
    JPH::Ref<JPH::TwoBodyConstraint> constraint; ///< From body b, or `anchor`, to body a.
    JPH::Body* anchor = nullptr;                 ///< Stands for the world; else null.
};

/// Lets a character carry what falls on it. A crate comes to rest on the inner body, inside the
/// controller's padding; Jolt would push the controller out, down into the floor, where no
/// movement satisfies both.
class HeadLoad final : public JPH::CharacterContactListener {
public:
    void OnContactAdded(const JPH::CharacterVirtual* character,
                        const JPH::CharacterContact& contact,
                        JPH::CharacterContactSettings& settings) override {
        if (contact.mMotionTypeB == JPH::EMotionType::Dynamic &&
            contact.mContactNormal.Dot(character->GetUp()) < -0.5F) {
            settings.mCanPushCharacter = false;
            // The inner body carries it; only a jump throws it up.
            settings.mCanReceiveImpulses =
                character->GetLinearVelocity().Dot(character->GetUp()) > 0.0F;
        }
    }
    void OnContactPersisted(const JPH::CharacterVirtual* character,
                            const JPH::CharacterContact& contact,
                            JPH::CharacterContactSettings& settings) override {
        OnContactAdded(character, contact, settings);
    }
};

struct World::Impl {
    explicit Impl(const WorldDesc& worldDesc, JobSystem* jobs)
        : desc(worldDesc), maxBodyPairs(resolvedMaxBodyPairs(worldDesc)),
          maxContactConstraints(resolvedMaxContactConstraints(worldDesc))
#ifndef JPH_DISABLE_TEMP_ALLOCATOR
          ,
          temp(resolvedTempBytes(worldDesc))
#endif
    {
        if (jobs != nullptr) {
            auto core = std::make_unique<CoreJobSystem>(*jobs, kMaxJobs, kMaxBarriers);
            coreJobs = core.get();
            jobSystem = std::move(core);
        } else {
            jobSystem = std::make_unique<JPH::JobSystemSingleThreaded>(kMaxJobs);
        }
        system.Init(desc.maxBodies, 0, maxBodyPairs, maxContactConstraints, trees, treeFilter,
                    pairFilter);
        system.SetGravity(toJolt(desc.gravity));
        system.SetContactListener(&contacts);
    }

    [[nodiscard]] std::uint8_t generationOf(std::uint32_t slot) const {
        return slot < bodyGeneration.size() ? bodyGeneration[slot] : std::uint8_t{0};
    }

    /// Whether `id` names a body of this world (slot in use, current generation).
    [[nodiscard]] bool live(const JPH::BodyID& id) const {
        const std::uint32_t slot = id.GetIndex();
        return slot < bodyUsed.size() && bodyUsed[slot] &&
               generationOf(slot) == id.GetSequenceNumber();
    }

    /// Jolt's id of a live body: the slot is the index and the generation Jolt's sequence
    /// number, so Jolt's own checks (body locks, the contact cache) reject stale ids as well.
    [[nodiscard]] JPH::BodyID bodyId(BodyId id) const {
        const JPH::BodyID joltId(id.value, id.generation);
        KAGAMI_ASSERT(id.isValid() && live(joltId), "unknown body id");
        return joltId;
    }

    /// Wakes the bodies in or just outside `bounds`, in id order: Jolt stops bodies up to the
    /// speculative contact distance apart, so one may rest a hair above another. A broadphase
    /// query's order depends on the tree layout, and it tests boxes that the tree may have widened
    /// since they were last fitted; a rebuild after rollback reproduces neither, so the bodies' own
    /// bounds decide.
    void wakeAround(JPH::AABox bounds) {
        bounds.ExpandBy(
            JPH::Vec3::sReplicate(system.GetPhysicsSettings().mSpeculativeContactDistance));
        JPH::Array<JPH::BodyID>& hits = nearby.mHits;
        nearby.Reset();
        system.GetBroadPhaseQuery().CollideAABox(bounds, nearby);
        const auto stale = std::ranges::remove_if(
            hits, [&](JPH::BodyID id) { return !this->bounds(id).Overlaps(bounds); });
        hits.erase(stale.begin(), stale.end());
        // A lambda, not a member-pointer projection: GCC 14 -O3 reports a false -Warray-bounds
        // when it inlines std::invoke on the member pointer.
        std::ranges::sort(hits,
                          [](JPH::BodyID a, JPH::BodyID b) { return a.GetIndex() < b.GetIndex(); });
        system.GetBodyInterfaceNoLock().ActivateBodies(hits.data(), static_cast<int>(hits.size()));
    }

    [[nodiscard]] JPH::AABox bounds(JPH::BodyID id) const {
        return system.GetBodyInterfaceNoLock().GetTransformedShape(id).GetWorldSpaceBounds();
    }

    void destroyBody(BodyId id) {
        const JPH::BodyID joltId = bodyId(id);
        JPH::BodyInterface& bodies = system.GetBodyInterfaceNoLock();
        bodies.RemoveBody(joltId);
        bodies.DestroyBody(joltId);
        freeSlot(id);
    }

    /// Marks a removed body's slot free, with the next generation.
    void freeSlot(BodyId id) {
        markUsed(bodyUsed, id.value, false);
        if (id.value < freshBodies.size()) {
            freshBodies[id.value] = false;
        }
        bodyGeneration[id.value] = static_cast<std::uint8_t>(id.generation + 1); // Wraps at 256.
        --bodyCount;
    }

    /// The lowest free body slot and its generation; invalid when full.
    [[nodiscard]] BodyId freeBody() const {
        const std::uint32_t slot = lowestFree(bodyUsed, desc.maxBodies);
        return {.value = slot, .generation = generationOf(slot)};
    }

    /// Records a body that Jolt just created under `id`.
    void takeSlot(BodyId id, const ContactBody& info) {
        markUsed(bodyUsed, id.value, true);
        markUsed(freshBodies, id.value, true);
        if (bodyGeneration.size() <= id.value) {
            bodyGeneration.resize(std::size_t{id.value} + 1, 0);
        }
        bodyGeneration[id.value] = id.generation;
        ++bodyCount;
        contacts.setBody(id.value, info);
    }

    // characters.cpp

    [[nodiscard]] Character& character(CharacterId id);
    /// (Re)creates the controller and inner body of `character`, `halfHeight` tall, at `pose`.
    void createController(Character& character, CharacterId id, float halfHeight, const Pose& pose);
    void releaseCharacter(Character& character);
    /// Refreshes the contacts and ground state of the characters touching a body that was
    /// removed, recreated or placed since the last step: they would still name it, so a removed
    /// floor would keep a character grounded and a reused slot would lend it another body's
    /// velocity.
    void refreshStaleCharacters();
    void refreshContacts(Character& character);
    void resizeCharacter(Character& character, float halfHeight);
    void moveCharacter(Character& character, const CharacterMove& move, float dt);
    /// The character ids and their sizes.
    void writeCharacters(BinaryWriter& out) const;
    [[nodiscard]] static std::vector<float> readHalfHeights(BinaryReader& in, std::size_t count);
    /// Gives the characters the sizes read from a saved state, in id order. Call before Jolt
    /// restores the bodies, which it takes as they are.
    void restoreSizes(std::span<const float> halfHeights);
    [[nodiscard]] bool restoreCharacters(JPH::StateRecorderImpl& recorder);

    // joints.cpp

    /// The joint named `id`, or the end of `joints`.
    [[nodiscard]] std::vector<Joint>::iterator findJoint(JointId id);
    void createJoint(const JointDesc& jointDesc, JointId id);
    /// Destroys the constraint of `joint`, which stays in `joints`.
    void releaseJoint(Joint& joint);
    /// Destroys a joint and wakes its bodies. Returns the next one.
    std::vector<Joint>::iterator eraseJoint(std::vector<Joint>::iterator joint);
    void removeJointsOf(BodyId body);
    /// Drops the impulses that the joints of a body placed elsewhere applied last.
    void coolJointsOf(BodyId body);
    /// Wakes the dynamic bodies of `joint`.
    void wakeJoint(const Joint& joint);
    /// Bodies do not fall asleep while a motor moves them.
    void wakeDriven();
    /// The joint ids, and whether they are those of this world.
    void writeJoints(BinaryWriter& out) const;
    [[nodiscard]] bool readJoints(BinaryReader& in) const;

    /// Writes the ids marked in `used`: a count, then the ids in order.
    static void writeIds(BinaryWriter& out, const std::vector<bool>& used) {
        out.u32(static_cast<std::uint32_t>(std::ranges::count(used, true)));
        for (std::uint32_t index = 0; index < used.size(); ++index) {
            if (used[index]) {
                out.u32(index);
            }
        }
    }

    [[nodiscard]] std::vector<bool> characterSlots() const {
        std::vector<bool> used(characters.size());
        std::ranges::transform(characters, used.begin(), [](const Character& character) {
            return character.controller != nullptr;
        });
        return used;
    }

    WorldDesc desc;
    JPH::uint maxBodyPairs = 0;
    JPH::uint maxContactConstraints = 0;
    layers::Trees trees;
    layers::TreeFilter treeFilter;
    layers::PairFilter pairFilter;
#ifdef JPH_DISABLE_TEMP_ALLOCATOR
    JPH::TempAllocatorMalloc temp; ///< Sanitizer builds: heap blocks that ASan can check.
#else
    JPH::TempAllocatorImplWithMallocFallback temp;
#endif
    std::unique_ptr<JPH::JobSystem> jobSystem;
    CoreJobSystem* coreJobs = nullptr; ///< jobSystem when stepping on the core job system.
    JPH::PhysicsSystem system;
    std::vector<bool> bodyUsed;
    /// By slot: the generation of the slot's body, or of the next body when free. Part of the
    /// saved state, so ids allocated after a rollback match the original run.
    std::vector<std::uint8_t> bodyGeneration;
    std::uint32_t bodyCount = 0;
    Contacts contacts;
    /// Scratch of wakeAround().
    JPH::AllHitCollisionCollector<JPH::CollideShapeBodyCollector> nearby;
    /// Live bodies added or placed since the last step: their contact cache is invalidated and
    /// the characters touching them refresh before the next step. Part of the saved state:
    /// rebuilding the world re-adds every body.
    std::vector<bool> freshBodies;
    std::vector<Joint> joints; ///< Sorted by id.
    HeadLoad headLoad;
    std::vector<Character> characters; ///< By id.
    /// step() scratch: index into the moves span per character id (kNoMove when none).
    std::vector<std::uint32_t> moveOf;
    std::uint32_t characterCount = 0;
};

} // namespace kagami::physics
