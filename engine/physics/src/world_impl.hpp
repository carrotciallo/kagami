// SPDX-License-Identifier: Apache-2.0
#pragma once
// World::Impl and the Jolt conversions shared by world.cpp and queries.cpp.
#include "job_adapter.hpp"
#include "jolt.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/physics/world.hpp>

#include <algorithm>
#include <format>
#include <memory>
#include <vector>

namespace kagami::physics {

inline constexpr JPH::uint kMaxBodyPairs = 65536;
inline constexpr JPH::uint kMaxContactConstraints = 16384;
inline constexpr JPH::uint kMaxJobs = 2048;
inline constexpr JPH::uint kMaxBarriers = 8;
inline constexpr std::size_t kTempBytes = std::size_t{16} * 1024 * 1024;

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

[[nodiscard]] inline Result<JPH::RefConst<JPH::Shape>> createShape(const ShapeDesc& desc,
                                                                   float density) {
    switch (desc.type) {
    case ShapeType::Box: {
        const float smallest =
            std::min({desc.halfExtents.x, desc.halfExtents.y, desc.halfExtents.z});
        JPH::BoxShapeSettings box(toJolt(desc.halfExtents),
                                  std::min(JPH::cDefaultConvexRadius, smallest * 0.5F));
        box.SetDensity(density);
        return shapeOrError(box.Create());
    }
    case ShapeType::Sphere: {
        JPH::SphereShapeSettings sphere(desc.radius);
        sphere.SetDensity(density);
        return shapeOrError(sphere.Create());
    }
    case ShapeType::Capsule: {
        JPH::CapsuleShapeSettings capsule(desc.halfHeight, desc.radius);
        capsule.SetDensity(density);
        return shapeOrError(capsule.Create());
    }
    }
    KAGAMI_ASSERT(false, "invalid ShapeType");
    return makeError(ErrorCode::InvalidArgument, "invalid ShapeType");
}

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

struct World::Impl {
    explicit Impl(const WorldDesc& worldDesc, JobSystem* jobs)
        : desc(worldDesc), broadPhaseLayers(layers::kCount, layers::kCount),
          objectPairs(layers::kCount) {
        objectPairs.EnableCollision(layers::kMoving, layers::kNonMoving);
        objectPairs.EnableCollision(layers::kMoving, layers::kMoving);
        broadPhaseLayers.MapObjectToBroadPhaseLayer(layers::kNonMoving,
                                                    JPH::BroadPhaseLayer(layers::kNonMoving));
        broadPhaseLayers.MapObjectToBroadPhaseLayer(layers::kMoving,
                                                    JPH::BroadPhaseLayer(layers::kMoving));
        objectVsBroadPhase = std::make_unique<JPH::ObjectVsBroadPhaseLayerFilterTable>(
            broadPhaseLayers, layers::kCount, objectPairs, layers::kCount);
        if (jobs != nullptr) {
            auto core = std::make_unique<CoreJobSystem>(*jobs, kMaxJobs, kMaxBarriers);
            coreJobs = core.get();
            jobSystem = std::move(core);
        } else {
            jobSystem = std::make_unique<JPH::JobSystemSingleThreaded>(kMaxJobs);
        }
        system.Init(desc.maxBodies, 0, kMaxBodyPairs, kMaxContactConstraints, broadPhaseLayers,
                    *objectVsBroadPhase, objectPairs);
        system.SetGravity(toJolt(desc.gravity));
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

    /// Wakes the bodies overlapping `bounds`, in id order (a broadphase query's order depends on
    /// the tree layout, which a rebuild after rollback does not reproduce).
    void wakeAround(const JPH::AABox& bounds) {
        JPH::AllHitCollisionCollector<JPH::CollideShapeBodyCollector> hits;
        system.GetBroadPhaseQuery().CollideAABox(
            bounds, hits, system.GetDefaultBroadPhaseLayerFilter(layers::kMoving),
            system.GetDefaultLayerFilter(layers::kMoving));
        // A lambda, not a member-pointer projection: GCC 14 -O3 reports a false -Warray-bounds
        // when it inlines std::invoke on the member pointer.
        std::ranges::sort(hits.mHits,
                          [](JPH::BodyID a, JPH::BodyID b) { return a.GetIndex() < b.GetIndex(); });
        system.GetBodyInterfaceNoLock().ActivateBodies(hits.mHits.data(),
                                                       static_cast<int>(hits.mHits.size()));
    }

    [[nodiscard]] JPH::AABox bounds(JPH::BodyID id) const {
        return system.GetBodyInterfaceNoLock().GetTransformedShape(id).GetWorldSpaceBounds();
    }

    void destroyBody(BodyId id) {
        const JPH::BodyID joltId = bodyId(id);
        JPH::BodyInterface& bodies = system.GetBodyInterfaceNoLock();
        bodies.RemoveBody(joltId);
        bodies.DestroyBody(joltId);
        markUsed(bodyUsed, id.value, false);
        if (id.value < freshBodies.size()) {
            freshBodies[id.value] = false;
        }
        bodyGeneration[id.value] = static_cast<std::uint8_t>(id.generation + 1); // Wraps at 256.
        --bodyCount;
    }

    /// Refreshes the contacts and ground state of the characters touching a body that was
    /// removed, recreated or placed since the last step: they would still name it, so a removed
    /// floor would keep a character grounded and a reused slot would lend it another body's
    /// velocity.
    void refreshStaleCharacters() {
        const auto stale = [this](const JPH::BodyID& body) {
            return !body.IsInvalid() && (!live(body) || (body.GetIndex() < freshBodies.size() &&
                                                         freshBodies[body.GetIndex()]));
        };
        for (const JPH::Ref<JPH::CharacterVirtual>& character : characters) {
            if (character == nullptr || (!stale(character->GetGroundBodyID()) &&
                                         std::ranges::none_of(character->GetActiveContacts(),
                                                              [&stale](const auto& contact) {
                                                                  return stale(contact.mBodyB);
                                                              }))) {
                continue;
            }
            character->RefreshContacts(system.GetDefaultBroadPhaseLayerFilter(layers::kMoving),
                                       system.GetDefaultLayerFilter(layers::kMoving), {}, {}, temp);
        }
    }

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
        std::ranges::transform(characters, used.begin(),
                               [](const auto& character) { return character != nullptr; });
        return used;
    }

    [[nodiscard]] JPH::CharacterVirtual& character(CharacterId id) const {
        KAGAMI_ASSERT(id.value < characters.size() && characters[id.value] != nullptr,
                      "unknown character id");
        return *characters[id.value];
    }

    void moveCharacter(JPH::CharacterVirtual& character, const CharacterMove& move, float dt) {
        // Jolt's CharacterVirtual sample controller: ground velocity on ground, jump when
        // grounded, gravity always, input velocity added on top.
        character.UpdateGroundVelocity();
        const JPH::Vec3 up = character.GetUp();
        const JPH::Vec3 vertical = character.GetLinearVelocity().Dot(up) * up;
        const JPH::Vec3 ground = character.GetGroundVelocity();
        JPH::Vec3 velocity = vertical;
        const bool towardsGround = (vertical.GetY() - ground.GetY()) < 0.1F;
        if (character.GetGroundState() == JPH::CharacterVirtual::EGroundState::OnGround &&
            !character.IsSlopeTooSteep(character.GetGroundNormal())) {
            velocity = ground;
            if (move.jumpSpeed > 0.0F && towardsGround) {
                velocity += move.jumpSpeed * up;
            }
        }
        velocity += system.GetGravity() * dt;
        velocity += toJolt(move.velocity);
        character.SetLinearVelocity(velocity);
        const JPH::CharacterVirtual::ExtendedUpdateSettings settings;
        character.ExtendedUpdate(dt, system.GetGravity(), settings,
                                 system.GetDefaultBroadPhaseLayerFilter(layers::kMoving),
                                 system.GetDefaultLayerFilter(layers::kMoving), {}, {}, temp);
    }

    WorldDesc desc;
    JPH::BroadPhaseLayerInterfaceTable broadPhaseLayers;
    JPH::ObjectLayerPairFilterTable objectPairs;
    std::unique_ptr<JPH::ObjectVsBroadPhaseLayerFilterTable> objectVsBroadPhase;
#ifdef JPH_DISABLE_TEMP_ALLOCATOR
    JPH::TempAllocatorMalloc temp; ///< Sanitizer builds: heap blocks that ASan can check.
#else
    JPH::TempAllocatorImpl temp{kTempBytes};
#endif
    std::unique_ptr<JPH::JobSystem> jobSystem;
    CoreJobSystem* coreJobs = nullptr; ///< jobSystem when stepping on the core job system.
    JPH::PhysicsSystem system;
    std::vector<bool> bodyUsed;
    /// By slot: the generation of the slot's body, or of the next body when free. Part of the
    /// saved state, so ids allocated after a rollback match the original run.
    std::vector<std::uint8_t> bodyGeneration;
    std::uint32_t bodyCount = 0;
    /// Live bodies added or placed since the last step: their contact cache is invalidated and
    /// the characters touching them refresh before the next step. Part of the saved state:
    /// rebuilding the world re-adds every body.
    std::vector<bool> freshBodies;
    std::vector<JPH::Ref<JPH::CharacterVirtual>> characters; ///< By id; null when free.
    /// step() scratch: index into the moves span per character id (kNoMove when none).
    std::vector<std::uint32_t> moveOf;
    std::uint32_t characterCount = 0;
};

} // namespace kagami::physics
