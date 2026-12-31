// SPDX-License-Identifier: Apache-2.0
#include "world_impl.hpp"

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
#include <ranges>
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
/// Logs a failed Jolt assertion before Jolt stops at its breakpoint. Lets PhysicsSystem::Update
/// return recoverable EPhysicsUpdateError overflows instead of trapping.
bool assertFailed(const char* expression, const char* message, const char* file, JPH::uint line) {
    if (expression != nullptr &&
        std::string_view(expression) == "errors == EPhysicsUpdateError::None") {
        return false;
    }
    logError("jolt assertion {} ({}) failed at {}:{}", expression,
             message != nullptr ? message : "", file, line);
    return true;
}
#endif

/// The surface a contact touches at `subShape`.
[[nodiscard]] Surface surfaceAt(const JPH::Body& body, const JPH::SubShapeID& subShape) {
    return slotSurface(body, subShape)
        .value_or(Surface{.friction = body.GetFriction(), .restitution = body.GetRestitution()});
}

/// Jolt's default combinations, per sub-shape: the geometric mean of the frictions and the larger
/// restitution.
float combineFriction(const JPH::Body& a, const JPH::SubShapeID& subShapeA, const JPH::Body& b,
                      const JPH::SubShapeID& subShapeB) {
    return JPH::Sqrt(surfaceAt(a, subShapeA).friction * surfaceAt(b, subShapeB).friction);
}
float combineRestitution(const JPH::Body& a, const JPH::SubShapeID& subShapeA, const JPH::Body& b,
                         const JPH::SubShapeID& subShapeB) {
    return std::max(surfaceAt(a, subShapeA).restitution, surfaceAt(b, subShapeB).restitution);
}

/// Jolt derives the mass of primitives from their density. A cooked shape is shared by bodies of
/// different densities, and a mesh has no volume.
void setColliderMass(JPH::BodyCreationSettings& settings, const BodyDesc& desc) {
    settings.mOverrideMassProperties = JPH::EOverrideMassProperties::MassAndInertiaProvided;
    if (desc.shape.collider->isMesh()) { // Kinematic: Jolt asks for a mass and never uses it.
        settings.mMassPropertiesOverride.SetMassAndInertiaOfSolidBox(JPH::Vec3::sOne(), 1.0F);
        return;
    }
    settings.mMassPropertiesOverride = settings.GetShape()->GetMassProperties();
    settings.mMassPropertiesOverride.ScaleToMass(settings.mMassPropertiesOverride.mMass *
                                                 desc.density / kColliderDensity);
}

constexpr JPH::EStateRecorderState kJoltState = JPH::EStateRecorderState::Global |
                                                JPH::EStateRecorderState::Bodies |
                                                JPH::EStateRecorderState::Contacts;

[[nodiscard]] std::string updateErrorMessage(JPH::EPhysicsUpdateError error, JPH::uint maxPairs,
                                             JPH::uint maxConstraints) {
    std::string flags;
    const auto add = [&](JPH::EPhysicsUpdateError bit, std::string_view label) {
        if ((error & bit) != JPH::EPhysicsUpdateError::None) {
            if (!flags.empty()) {
                flags += ", ";
            }
            flags += label;
        }
    };
    add(JPH::EPhysicsUpdateError::BodyPairCacheFull,
        std::format("body pairs (limit {})", maxPairs));
    add(JPH::EPhysicsUpdateError::ContactConstraintsFull,
        std::format("contact constraints (limit {})", maxConstraints));
    add(JPH::EPhysicsUpdateError::ManifoldCacheFull,
        std::format("contact manifolds (constraint limit {})", maxConstraints));
    return std::format("physics step overflowed: {}", flags);
}

} // namespace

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

Result<World> World::create(const WorldDesc& desc, JobSystem* jobs) {
    if (desc.maxBodies == 0 || desc.maxBodies > JPH::PhysicsSystem::cMaxBodiesLimit) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("physics maxBodies ({}) must be in [1, {}]", desc.maxBodies,
                                     JPH::PhysicsSystem::cMaxBodiesLimit));
    }
    if (desc.maxBodyPairs > JPH::ContactConstraintManager::cMaxBodyPairsLimit) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("physics maxBodyPairs ({}) exceeds limit {}",
                                     desc.maxBodyPairs,
                                     JPH::ContactConstraintManager::cMaxBodyPairsLimit));
    }
    if (desc.maxContactConstraints > JPH::ContactConstraintManager::cMaxContactConstraintsLimit) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("physics maxContactConstraints ({}) exceeds limit {}",
                                     desc.maxContactConstraints,
                                     JPH::ContactConstraintManager::cMaxContactConstraintsLimit));
    }
    initializeJolt();
    auto impl = std::make_unique<Impl>(desc, jobs);
    impl->system.SetCombineFriction(combineFriction);
    impl->system.SetCombineRestitution(combineRestitution);
    return World(std::move(impl));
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
        id = w.freeBody();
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
    const bool mesh = desc.shape.type == ShapeType::Collider && desc.shape.collider->isMesh();
    KAGAMI_ASSERT(!mesh || (desc.motion != Motion::Dynamic && desc.role == Role::Solid),
                  "a mesh collider is static or kinematic, and solid");
    JPH::BodyCreationSettings settings(*shape, toJolt(desc.pose.position),
                                       toJolt(desc.pose.rotation), toJolt(desc.motion),
                                       layers::make(desc.collision, moving));
    settings.mFriction = desc.surface.friction;
    settings.mRestitution = desc.surface.restitution;
    settings.mLinearVelocity = toJolt(desc.linearVelocity);
    settings.mAngularVelocity = toJolt(desc.angularVelocity);
    settings.mLinearDamping = desc.linearDamping;
    settings.mAngularDamping = desc.angularDamping;
    settings.mGravityFactor = desc.gravityFactor;
    settings.mAllowedDOFs = static_cast<JPH::EAllowedDOFs>(
        ~desc.lockedAxes & static_cast<std::uint32_t>(JPH::EAllowedDOFs::All));
    settings.mMotionQuality = desc.sweep == Sweep::Linear ? JPH::EMotionQuality::LinearCast
                                                          : JPH::EMotionQuality::Discrete;
    settings.mIsSensor = desc.role == Role::Sensor;
    // An active sensor also sees sleeping bodies.
    settings.mAllowSleeping = !settings.mIsSensor;
    settings.mEnhancedInternalEdgeRemoval = mesh;
    if (desc.shape.type == ShapeType::Collider) {
        setColliderMass(settings, desc);
    }
    JPH::BodyInterface& bodies = w.system.GetBodyInterfaceNoLock();
    const JPH::BodyID joltId(id.value, id.generation);
    const JPH::Body* body = bodies.CreateBodyWithID(joltId, settings);
    KAGAMI_ASSERT(body != nullptr, "Jolt rejected a free body id");
    bodies.AddBody(joltId, moving ? JPH::EActivation::Activate : JPH::EActivation::DontActivate);
    w.takeSlot(
        id, {.user = desc.user, .material = desc.surface.material, .reports = desc.reportContacts});
    if (!moving) {
        w.wakeAround(w.bounds(joltId)); // Sleeping bodies it overlaps are pushed out.
    }
    return id;
}

void World::removeBody(BodyId id) {
    Impl& w = *impl_;
    const JPH::AABox bounds = w.bounds(w.bodyId(id));
    w.removeJointsOf(id);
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
    // Sleeping bodies resting on it fall; those it now overlaps (it may be static) are pushed.
    w.wakeAround(before);
    w.wakeAround(w.bounds(joltId));
    bodies.SetLinearAndAngularVelocity(joltId, JPH::Vec3::sZero(), JPH::Vec3::sZero());
    // Contacts cached at the old place would warm-start the next step.
    markUsed(w.freshBodies, id.value, true);
    w.coolJointsOf(id);
}

void World::moveKinematic(BodyId id, const Pose& target, float seconds) {
    Impl& w = *impl_;
    w.system.GetBodyInterfaceNoLock().MoveKinematic(w.bodyId(id), toJolt(target.position),
                                                    toJolt(target.rotation), seconds);
}

void World::addImpulse(BodyId id, const Vec3& impulse, const std::optional<Vec3d>& point) {
    Impl& w = *impl_;
    const JPH::BodyID joltId = w.bodyId(id);
    JPH::BodyInterface& bodies = w.system.GetBodyInterfaceNoLock();
    KAGAMI_ASSERT(bodies.GetMotionType(joltId) == JPH::EMotionType::Dynamic,
                  "only dynamic bodies take impulses");
    if (point) {
        bodies.AddImpulse(joltId, toJolt(impulse), toJolt(*point));
    } else {
        bodies.AddImpulse(joltId, toJolt(impulse));
    }
}

void World::addAngularImpulse(BodyId id, const Vec3& impulse) {
    Impl& w = *impl_;
    const JPH::BodyID joltId = w.bodyId(id);
    auto& bodies = w.system.GetBodyInterfaceNoLock();
    KAGAMI_ASSERT(bodies.GetMotionType(joltId) == JPH::EMotionType::Dynamic,
                  "only dynamic bodies take angular impulses");
    bodies.AddAngularImpulse(joltId, toJolt(impulse));
}

void World::rotateBody(BodyId id, const Quat& delta) {
    Impl& w = *impl_;
    const JPH::BodyID joltId = w.bodyId(id);
    auto& bodies = w.system.GetBodyInterfaceNoLock();
    KAGAMI_ASSERT(bodies.GetMotionType(joltId) == JPH::EMotionType::Dynamic,
                  "only dynamic bodies are steered");
    const BodyState state = bodyState(id);
    bodies.SetPositionAndRotation(joltId, toJolt(state.pose.position),
                                  toJolt(normalize(delta * state.pose.rotation)),
                                  JPH::EActivation::Activate);
    bodies.SetLinearAndAngularVelocity(joltId, toJolt(rotate(delta, state.linearVelocity)),
                                       toJolt(rotate(delta, state.angularVelocity)));
}

Result<void> World::step(float seconds, std::span<const CharacterMove> moves) {
    Impl& w = *impl_;
    // Index the moves once (the first per character wins), then step characters in id order.
    constexpr std::uint32_t kNoMove = UINT32_MAX;
    w.moveOf.assign(w.characters.size(), kNoMove);
    for (std::uint32_t i = 0; i < moves.size(); ++i) {
        const std::uint32_t id = moves[i].id.value;
        if (id < w.moveOf.size() && w.moveOf[id] == kNoMove) {
            w.moveOf[id] = i;
        }
    }
    w.refreshStaleCharacters();
    w.contacts.beginStep(w.system, seconds);
    for (std::uint32_t slot = 0; slot < w.characters.size(); ++slot) {
        if (w.characters[slot].controller != nullptr) {
            w.moveCharacter(w.characters[slot],
                            w.moveOf[slot] != kNoMove ? moves[w.moveOf[slot]]
                                                      : CharacterMove{.id = CharacterId{slot}},
                            seconds);
        }
    }
    JPH::BodyInterface& bodies = w.system.GetBodyInterfaceNoLock();
    for (std::uint32_t index = 0; index < w.freshBodies.size(); ++index) {
        if (w.freshBodies[index]) {
            bodies.InvalidateContactCache(JPH::BodyID(index, w.bodyGeneration[index]));
        }
    }
    w.freshBodies.clear();
    w.wakeDriven();
    const JPH::EPhysicsUpdateError error = w.system.Update(seconds, 1, &w.temp, w.jobSystem.get());
    if (w.coreJobs != nullptr) {
        // Core jobs still reference finished Jolt jobs; release them before the next step.
        w.coreJobs->drain();
    }
    w.contacts.endStep(w.system);
    if (error != JPH::EPhysicsUpdateError::None) {
        return makeError(ErrorCode::OutOfMemory,
                         updateErrorMessage(error, w.maxBodyPairs, w.maxContactConstraints));
    }
    return {};
}

std::span<const ContactEvent> World::contacts() const noexcept {
    return impl_->contacts.events();
}

void World::clear() {
    Impl& w = *impl_;
    for (Joint& joint : w.joints) {
        w.releaseJoint(joint);
    }
    w.joints.clear();
    for (Character& character : w.characters) {
        if (character.controller != nullptr) {
            w.releaseCharacter(character);
        }
    }
    w.characters.clear();
    for (std::uint32_t index = 0; index < w.bodyUsed.size(); ++index) {
        if (w.bodyUsed[index]) {
            w.destroyBody(BodyId{.value = index, .generation = w.bodyGeneration[index]});
        }
    }
    w.freshBodies.clear();
    w.bodyGeneration.clear();
    w.contacts.clear();
}

void World::saveState(BinaryWriter& out) const {
    const Impl& w = *impl_;
    JPH::StateRecorderImpl recorder;
    // Jolt keeps constraints in an order that a rebuild does not reproduce.
    w.system.SaveState(recorder, kJoltState);
    for (const Joint& joint : w.joints) {
        joint.constraint->SaveState(recorder);
    }
    for (std::uint32_t slot = 0; slot < w.characters.size(); ++slot) {
        if (w.characters[slot].controller != nullptr) {
            recorder.Write(slot);
            w.characters[slot].controller->SaveState(recorder);
        }
    }
    const std::string data = recorder.GetData();
    // Topology first: restoreState() checks it before Jolt sees the stream.
    Impl::writeIds(out, w.bodyUsed);
    w.writeCharacters(out);
    Impl::writeIds(out, w.freshBodies);
    out.u32(static_cast<std::uint32_t>(w.bodyGeneration.size()));
    out.bytes(std::as_bytes(std::span(w.bodyGeneration)));
    w.contacts.write(out);
    w.writeJoints(out);
    out.u64(data.size());
    out.bytes(std::as_bytes(std::span(data)));
}

Result<void> World::restoreState(std::span<const std::byte> bytes) {
    Impl& w = *impl_;
    const auto malformed = [] {
        return makeError(ErrorCode::InvalidArgument, "physics state does not match this world");
    };
    BinaryReader in(bytes);
    // Reads a count and ids written by writeIds() as a mask; fails unless ids ascend below
    // `capacity`.
    const auto readIds = [&in](std::uint32_t capacity) {
        std::vector<bool> used;
        const std::uint32_t count = in.u32();
        for (std::uint32_t i = 0; i < count && in.ok(); ++i) {
            const std::uint32_t index = in.u32();
            if (index < used.size() || index >= capacity) {
                in.fail();
                break;
            }
            markUsed(used, index, true);
        }
        return used;
    };
    const std::vector<bool> bodies = readIds(w.desc.maxBodies);
    const std::vector<bool> characters = readIds(w.desc.maxCharacters);
    const std::vector<float> halfHeights =
        Impl::readHalfHeights(in, static_cast<std::size_t>(std::ranges::count(characters, true)));
    std::vector<bool> fresh = readIds(w.desc.maxBodies);
    const std::uint32_t slots = in.u32();
    if (slots > w.desc.maxBodies) {
        in.fail();
    }
    const std::span<const std::byte> generationBytes = in.bytes(in.ok() ? slots : 0);
    std::vector<ContactEvent> contacts = Contacts::read(in, w.desc.maxBodies);
    if (!w.readJoints(in)) {
        return malformed();
    }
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
    std::vector<std::uint8_t> generations(generationBytes.size());
    std::ranges::transform(generationBytes, generations.begin(),
                           [](std::byte b) { return std::to_integer<std::uint8_t>(b); });
    // Fresh bodies are live, and every live body has the generation Jolt's stream names it by.
    const bool consistent =
        fresh.size() <= bodies.size() &&
        std::ranges::equal(fresh, bodies | std::views::take(fresh.size()),
                           [](bool isFresh, bool used) { return !isFresh || used; }) &&
        generations.size() >= bodies.size() &&
        std::ranges::all_of(std::views::iota(std::size_t{0}, bodies.size()), [&](std::size_t i) {
            return !bodies[i] || generations[i] == w.generationOf(static_cast<std::uint32_t>(i));
        });
    if (!in.ok() || in.remaining() != 0 || !consistent || !sameIds(bodies, w.bodyUsed) ||
        !sameIds(characters, w.characterSlots())) {
        return malformed();
    }
    w.restoreSizes(halfHeights);
    JPH::StateRecorderImpl recorder;
    recorder.WriteBytes(data.data(), data.size());
    recorder.Rewind();
    if (!w.system.RestoreState(recorder)) {
        return malformed();
    }
    for (const Joint& joint : w.joints) {
        joint.constraint->RestoreState(recorder);
    }
    if (!w.restoreCharacters(recorder)) {
        return malformed();
    }
    w.freshBodies = std::move(fresh);
    w.bodyGeneration = std::move(generations);
    w.contacts.restore(std::move(contacts));
    return {};
}

std::uint32_t World::bodyCount() const noexcept {
    return impl_->bodyCount;
}

std::uint32_t World::characterCount() const noexcept {
    return impl_->characterCount;
}

std::uint32_t World::jointCount() const noexcept {
    return static_cast<std::uint32_t>(impl_->joints.size());
}

} // namespace kagami::physics
