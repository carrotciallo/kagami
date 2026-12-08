// SPDX-License-Identifier: Apache-2.0
#include "job_adapter.hpp"
#include "jolt.hpp"

#include <kagami/core/assert.hpp>
#include <kagami/core/log.hpp>
#include <kagami/physics/world.hpp>

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <format>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace kagami::physics {

namespace {

/// Jolt's default trace hook breaks into the debugger; its messages go to the log instead.
// NOLINTBEGIN(cert-dcl50-cpp,modernize-avoid-variadic-functions,cppcoreguidelines-pro-type-vararg,cppcoreguidelines-pro-bounds-array-to-pointer-decay):
// Jolt's TraceFunction is a C variadic; va_list forwarding needs these.
void trace(const char* format, ...) {
    std::array<char, 512> text{};
    std::va_list args;
    va_start(args, format);
    static_cast<void>(std::vsnprintf(text.data(), text.size(), format, args));
    va_end(args);
    logWarn("jolt: {}", text.data());
}
// NOLINTEND(cert-dcl50-cpp,modernize-avoid-variadic-functions,cppcoreguidelines-pro-type-vararg,cppcoreguidelines-pro-bounds-array-to-pointer-decay)

#ifdef JPH_ENABLE_ASSERTS
/// Logs a failed Jolt assertion before Jolt stops at its breakpoint.
bool assertFailed(const char* expression, const char* message, const char* file, JPH::uint line) {
    logError("jolt assertion {} ({}) failed at {}:{}", expression,
             message != nullptr ? message : "", file, line);
    return true;
}
#endif

/// Registers Jolt's allocator, factory, hooks and types once per process.
void initializeJolt() {
    static std::once_flag once;
    std::call_once(once, [] {
        JPH::Trace = trace;
#ifdef JPH_ENABLE_ASSERTS
        JPH::AssertFailed = assertFailed;
#endif
        JPH::RegisterDefaultAllocator();
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): process-lifetime Jolt singleton.
        JPH::Factory::sInstance = new JPH::Factory();
        JPH::RegisterTypes();
    });
}

constexpr JPH::uint kMaxBodyPairs = 65536;
constexpr JPH::uint kMaxContactConstraints = 16384;
constexpr JPH::uint kMaxJobs = 2048;
constexpr JPH::uint kMaxBarriers = 8;
/// Bound on ids read from a saved state (Jolt's body index range).
constexpr std::uint32_t kMaxIds = JPH::BodyID::cMaxBodyIndex + 1;
constexpr std::size_t kTempBytes = std::size_t{16} * 1024 * 1024;

[[nodiscard]] JPH::RVec3 toJolt(const Vec3d& v) {
    return {v.x, v.y, v.z};
}
[[nodiscard]] JPH::Vec3 toJolt(const Vec3& v) {
    return {v.x, v.y, v.z};
}
[[nodiscard]] JPH::Quat toJolt(const Quat& q) {
    return {q.x, q.y, q.z, q.w};
}
[[nodiscard]] Vec3d fromJolt(JPH::RVec3Arg v) {
    return {v.GetX(), v.GetY(), v.GetZ()};
}
[[nodiscard]] Vec3 fromJolt(JPH::Vec3Arg v) {
    return {v.GetX(), v.GetY(), v.GetZ()};
}
[[nodiscard]] Quat fromJolt(JPH::QuatArg q) {
    return {q.GetX(), q.GetY(), q.GetZ(), q.GetW()};
}

[[nodiscard]] Result<JPH::RefConst<JPH::Shape>>
shapeOrError(const JPH::ShapeSettings::ShapeResult& result) {
    if (result.HasError()) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("invalid collision shape: {}", result.GetError()));
    }
    return JPH::RefConst<JPH::Shape>(result.Get());
}

[[nodiscard]] Result<JPH::RefConst<JPH::Shape>> createShape(const ShapeDesc& desc, float density) {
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

[[nodiscard]] JPH::EMotionType toJolt(Motion motion) {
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
[[nodiscard]] std::uint32_t lowestFree(const std::vector<bool>& used, std::uint32_t capacity) {
    const auto it = std::ranges::find(used, false);
    const auto index = static_cast<std::uint32_t>(it - used.begin());
    return index < capacity ? index : kInvalidId;
}

void markUsed(std::vector<bool>& used, std::uint32_t index, bool value) {
    if (used.size() <= index) {
        used.resize(std::size_t{index} + 1, false);
    }
    used[index] = value;
}

} // namespace

struct World::Impl {
    explicit Impl(const WorldDesc& worldDesc, JobSystem* jobs)
        : desc(worldDesc), broadPhaseLayers(layers::kCount, layers::kCount),
          objectPairs(layers::kCount), temp(kTempBytes) {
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

    [[nodiscard]] JPH::BodyID bodyId(BodyId id) const {
        KAGAMI_ASSERT(id.value < bodyUsed.size() && bodyUsed[id.value], "unknown body id");
        return JPH::BodyID(id.value, 0);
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
        std::ranges::sort(hits.mHits, [](JPH::BodyID a, JPH::BodyID b) {
            return a.GetIndexAndSequenceNumber() < b.GetIndexAndSequenceNumber();
        });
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
        --bodyCount;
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
    JPH::TempAllocatorImpl temp;
    std::unique_ptr<JPH::JobSystem> jobSystem;
    CoreJobSystem* coreJobs = nullptr; ///< jobSystem when stepping on the core job system.
    JPH::PhysicsSystem system;
    std::vector<bool> bodyUsed;
    std::uint32_t bodyCount = 0;
    /// Bodies added since the last step. A new body may reuse a removed body's id (and Jolt
    /// BodyID) in the same frame, so its contact cache is invalidated before the next step.
    /// Part of the saved state: rebuilding the world re-adds every body.
    std::vector<bool> freshBodies;
    std::vector<JPH::Ref<JPH::CharacterVirtual>> characters; ///< By id; null when free.
    std::uint32_t characterCount = 0;
};

Result<World> World::create(const WorldDesc& desc, JobSystem* jobs) {
    initializeJolt();
    return World(std::make_unique<Impl>(desc, jobs));
}

World::World(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
World::World(World&& other) noexcept = default;
World& World::operator=(World&& other) noexcept = default;

World::~World() {
    if (impl_ != nullptr) {
        clear();
    }
}

Result<BodyId> World::addBody(const BodyDesc& desc, BodyId id) {
    Impl& w = *impl_;
    if (!id.isValid()) {
        id.value = lowestFree(w.bodyUsed, w.desc.maxBodies);
        if (!id.isValid()) {
            return makeError(ErrorCode::OutOfMemory, "physics body limit reached");
        }
    }
    KAGAMI_ASSERT(id.value < w.desc.maxBodies &&
                      (id.value >= w.bodyUsed.size() || !w.bodyUsed[id.value]),
                  "body id is out of range or in use");
    auto shape = createShape(desc.shape, desc.density);
    if (!shape) {
        return std::unexpected(shape.error());
    }
    const bool moving = desc.motion != Motion::Static;
    JPH::BodyCreationSettings settings(*shape, toJolt(desc.pose.position),
                                       toJolt(desc.pose.rotation), toJolt(desc.motion),
                                       moving ? layers::kMoving : layers::kNonMoving);
    settings.mFriction = desc.friction;
    settings.mRestitution = desc.restitution;
    settings.mLinearVelocity = toJolt(desc.linearVelocity);
    settings.mAngularVelocity = toJolt(desc.angularVelocity);
    JPH::BodyInterface& bodies = w.system.GetBodyInterfaceNoLock();
    const JPH::BodyID joltId(id.value, 0);
    const JPH::Body* body = bodies.CreateBodyWithID(joltId, settings);
    KAGAMI_ASSERT(body != nullptr, "Jolt rejected a free body id");
    bodies.AddBody(joltId, moving ? JPH::EActivation::Activate : JPH::EActivation::DontActivate);
    markUsed(w.bodyUsed, id.value, true);
    markUsed(w.freshBodies, id.value, true);
    ++w.bodyCount;
    return id;
}

void World::removeBody(BodyId id) {
    Impl& w = *impl_;
    const JPH::AABox bounds = w.bounds(w.bodyId(id));
    w.destroyBody(id);
    w.wakeAround(bounds); // Sleeping bodies resting on it fall.
}

BodyState World::bodyState(BodyId id) const {
    const Impl& w = *impl_;
    const JPH::BodyID joltId = w.bodyId(id);
    const JPH::BodyInterface& bodies = w.system.GetBodyInterfaceNoLock();
    JPH::RVec3 position;
    JPH::Quat rotation = JPH::Quat::sIdentity();
    bodies.GetPositionAndRotation(joltId, position, rotation);
    return BodyState{.pose = {.position = fromJolt(position), .rotation = fromJolt(rotation)},
                     .linearVelocity = fromJolt(bodies.GetLinearVelocity(joltId)),
                     .angularVelocity = fromJolt(bodies.GetAngularVelocity(joltId))};
}

void World::teleport(BodyId id, const Pose& pose) {
    Impl& w = *impl_;
    const JPH::BodyID joltId = w.bodyId(id);
    JPH::BodyInterface& bodies = w.system.GetBodyInterfaceNoLock();
    const JPH::AABox before = w.bounds(joltId);
    bodies.SetPositionAndRotation(joltId, toJolt(pose.position), toJolt(pose.rotation),
                                  JPH::EActivation::Activate);
    w.wakeAround(before);
    bodies.SetLinearAndAngularVelocity(joltId, JPH::Vec3::sZero(), JPH::Vec3::sZero());
}

void World::moveKinematic(BodyId id, const Pose& target, float seconds) {
    Impl& w = *impl_;
    w.system.GetBodyInterfaceNoLock().MoveKinematic(w.bodyId(id), toJolt(target.position),
                                                    toJolt(target.rotation), seconds);
}

Result<CharacterId> World::addCharacter(const CharacterDesc& desc, CharacterId id) {
    Impl& w = *impl_;
    if (!id.isValid()) {
        id.value = lowestFree(w.characterSlots(), w.desc.maxCharacters);
        if (!id.isValid()) {
            return makeError(ErrorCode::OutOfMemory, "physics character limit reached");
        }
    }
    KAGAMI_ASSERT(id.value < w.desc.maxCharacters &&
                      (id.value >= w.characters.size() || w.characters[id.value] == nullptr),
                  "character id is out of range or in use");
    // The decorator holds its inner settings by reference count, so they live on the heap.
    const JPH::Ref<JPH::CapsuleShapeSettings> capsule =
        new JPH::CapsuleShapeSettings(desc.halfHeight, desc.radius);
    const JPH::RotatedTranslatedShapeSettings feetAtOrigin(
        JPH::Vec3(0.0F, desc.halfHeight + desc.radius, 0.0F), JPH::Quat::sIdentity(), capsule);
    const auto shape = shapeOrError(feetAtOrigin.Create());
    if (!shape) {
        return std::unexpected(shape.error());
    }
    const JPH::Ref<JPH::CharacterVirtualSettings> settings = new JPH::CharacterVirtualSettings();
    settings->mShape = *shape;
    settings->mMaxSlopeAngle = desc.maxSlope;
    // Deterministic id: Jolt's default draws from a process-global counter.
    settings->mID = JPH::CharacterID(id.value);
    if (w.characters.size() <= id.value) {
        w.characters.resize(std::size_t{id.value} + 1);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): the intrusive Ref owns it.
    w.characters[id.value] = new JPH::CharacterVirtual(settings, toJolt(desc.pose.position),
                                                       toJolt(desc.pose.rotation), &w.system);
    ++w.characterCount;
    return id;
}

void World::removeCharacter(CharacterId id) {
    Impl& w = *impl_;
    static_cast<void>(w.character(id));
    w.characters[id.value] = nullptr;
    --w.characterCount;
}

Pose World::characterPose(CharacterId id) const {
    const JPH::CharacterVirtual& character = impl_->character(id);
    return Pose{.position = fromJolt(character.GetPosition()),
                .rotation = fromJolt(character.GetRotation())};
}

void World::teleportCharacter(CharacterId id, const Pose& pose) {
    Impl& w = *impl_;
    JPH::CharacterVirtual& character = w.character(id);
    character.SetPosition(toJolt(pose.position));
    character.SetRotation(toJolt(pose.rotation));
    character.SetLinearVelocity(JPH::Vec3::sZero());
    // Contacts and ground state of the old place would carry over (ground velocity, jumps).
    character.RefreshContacts(w.system.GetDefaultBroadPhaseLayerFilter(layers::kMoving),
                              w.system.GetDefaultLayerFilter(layers::kMoving), {}, {}, w.temp);
}

void World::step(float seconds, std::span<const CharacterMove> moves) {
    Impl& w = *impl_;
    for (std::uint32_t slot = 0; slot < w.characters.size(); ++slot) {
        if (w.characters[slot] == nullptr) {
            continue;
        }
        const auto move = std::ranges::find(moves, CharacterId{slot}, &CharacterMove::id);
        w.moveCharacter(*w.characters[slot],
                        move != moves.end() ? *move : CharacterMove{.id = CharacterId{slot}},
                        seconds);
    }
    JPH::BodyInterface& bodies = w.system.GetBodyInterfaceNoLock();
    for (std::uint32_t index = 0; index < w.freshBodies.size(); ++index) {
        if (w.freshBodies[index] && w.bodyUsed[index]) {
            bodies.InvalidateContactCache(JPH::BodyID(index, 0));
        }
    }
    w.freshBodies.clear();
    const JPH::EPhysicsUpdateError error = w.system.Update(seconds, 1, &w.temp, w.jobSystem.get());
    KAGAMI_ASSERT(error == JPH::EPhysicsUpdateError::None,
                  "physics step overflowed a preallocated limit");
    if (w.coreJobs != nullptr) {
        // Core jobs still reference finished Jolt jobs; release them before the next step.
        w.coreJobs->drain();
    }
}

void World::clear() {
    Impl& w = *impl_;
    w.characters.clear();
    w.characterCount = 0;
    for (std::uint32_t index = 0; index < w.bodyUsed.size(); ++index) {
        if (w.bodyUsed[index]) {
            w.destroyBody(BodyId{index});
        }
    }
    w.freshBodies.clear();
}

void World::saveState(BinaryWriter& out) const {
    const Impl& w = *impl_;
    JPH::StateRecorderImpl recorder;
    w.system.SaveState(recorder, JPH::EStateRecorderState::All);
    for (std::uint32_t slot = 0; slot < w.characters.size(); ++slot) {
        if (w.characters[slot] != nullptr) {
            recorder.Write(slot);
            w.characters[slot]->SaveState(recorder);
        }
    }
    const std::string data = recorder.GetData();
    // Topology first: restoreState() checks it before Jolt sees the stream.
    Impl::writeIds(out, w.bodyUsed);
    Impl::writeIds(out, w.characterSlots());
    Impl::writeIds(out, w.freshBodies);
    out.u64(data.size());
    out.bytes(std::as_bytes(std::span(data)));
}

Result<void> World::restoreState(std::span<const std::byte> bytes) {
    Impl& w = *impl_;
    const auto malformed = [] {
        return makeError(ErrorCode::InvalidArgument, "physics state does not match this world");
    };
    BinaryReader in(bytes);
    // Reads a count and ids written by writeIds() as a mask; fails unless ids ascend.
    const auto readIds = [&in] {
        std::vector<bool> used;
        const std::uint32_t count = in.u32();
        for (std::uint32_t i = 0; i < count && in.ok(); ++i) {
            const std::uint32_t index = in.u32();
            if (index < used.size() || index >= kMaxIds) {
                in.fail();
                break;
            }
            markUsed(used, index, true);
        }
        return used;
    };
    const std::vector<bool> bodies = readIds();
    const std::vector<bool> characters = readIds();
    std::vector<bool> fresh = readIds();
    const std::uint64_t size = in.u64();
    const std::span<const std::byte> data = in.bytes(size);
    const auto sameIds = [](const std::vector<bool>& a, const std::vector<bool>& b) {
        const std::size_t common = std::min(a.size(), b.size());
        return std::equal(a.begin(), a.begin() + static_cast<std::ptrdiff_t>(common), b.begin()) &&
               std::none_of(a.begin() + static_cast<std::ptrdiff_t>(common), a.end(),
                            std::identity{}) &&
               std::none_of(b.begin() + static_cast<std::ptrdiff_t>(common), b.end(),
                            std::identity{});
    };
    if (!in.ok() || in.remaining() != 0 || !sameIds(bodies, w.bodyUsed) ||
        !sameIds(characters, w.characterSlots())) {
        return malformed();
    }
    JPH::StateRecorderImpl recorder;
    recorder.WriteBytes(data.data(), data.size());
    recorder.Rewind();
    if (!w.system.RestoreState(recorder)) {
        return malformed();
    }
    for (std::uint32_t slot = 0; slot < w.characters.size(); ++slot) {
        if (w.characters[slot] == nullptr) {
            continue;
        }
        std::uint32_t recorded = kInvalidId;
        recorder.Read(recorded);
        if (recorder.IsFailed() || recorded != slot) {
            return malformed();
        }
        w.characters[slot]->RestoreState(recorder);
    }
    if (recorder.IsFailed()) {
        return malformed();
    }
    w.freshBodies = std::move(fresh);
    return {};
}

std::uint32_t World::bodyCount() const noexcept {
    return impl_->bodyCount;
}

std::uint32_t World::characterCount() const noexcept {
    return impl_->characterCount;
}

} // namespace kagami::physics
