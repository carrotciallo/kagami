// SPDX-License-Identifier: Apache-2.0
// Cooked colliders and physics materials in a World: loading, limits, rollback, snapshots and
// sessions (docs/physics.md §3); contact events by entity (§4).
#include "collision_fixture.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

using namespace kagami::test;

World make(SimulationLibrary* collision) {
    auto world = World::create(Registry{}, nullptr, collision);
    REQUIRE(world.has_value());
    world->setJournaling(true);
    return std::move(*world);
}

Entity spawn(World& world, const RigidBody& body, const Vec3d& position) {
    const auto result =
        world.apply(SpawnEntity{.rigidBody = body, .transform = {.position = position}});
    REQUIRE(result.has_value());
    return result.value_or(CommandResult{}).entity;
}

std::string errorOf(World& world, const RigidBody& body) {
    const auto result = world.apply(SpawnEntity{.rigidBody = body});
    REQUIRE_FALSE(result.has_value());
    return result.error().message;
}

RigidBody bodyOf(const Guid& collider, MotionType motion = MotionType::Dynamic) {
    return {.motion = motion, .shape = ShapeKind::Collider, .collider = collider};
}

Vec3d positionOf(const World& world, Entity entity) {
    const auto* transform = world.registry().get<Transform>(entity);
    REQUIRE(transform != nullptr);
    return transform != nullptr ? transform->position : Vec3d{};
}

void run(World& world, int ticks) {
    for (int i = 0; i < ticks; ++i) {
        world.tick();
    }
}

/// What lies below (x, 5, 0).
kagami::physics::QueryHit below(const World& world, double x) {
    const auto hit = world.physicsWorld().castRay({x, 5.0, 0.0}, {0.0F, -1.0F, 0.0F}, 10.0);
    REQUIRE(hit.has_value());
    REQUIRE(hit->has_value());
    return hit->value_or(kagami::physics::QueryHit{});
}

/// How far a box with initial speed 0 slides along +X in 1 s on a 15 degree slope.
double slide(World& world, const RigidBody& slope, const RigidBody& box) {
    constexpr Quat kTilt{0.0F, 0.0F, -0.1305262F, 0.9914449F};
    const auto ground =
        world.apply(SpawnEntity{.rigidBody = slope, .transform = {.rotation = kTilt}});
    REQUIRE(ground.has_value());
    const Vec3 up = rotate(kTilt, Vec3{0.0F, 0.5F, 0.0F});
    const auto body = world.apply(SpawnEntity{
        .rigidBody = box, .transform = {.position = {up.x, up.y, up.z}, .rotation = kTilt}});
    REQUIRE(body.has_value());
    run(world, 60);
    const double distance = positionOf(world, body->entity).x - static_cast<double>(up.x);
    REQUIRE(world.apply(RemoveEntity{.entity = ground->entity}));
    REQUIRE(world.apply(RemoveEntity{.entity = body->entity}));
    return distance;
}

} // namespace

TEST_CASE("bodies take cooked colliders, scaled, and queries see their shape") {
    const ScratchDir dir("collision");
    const auto library = CollisionAssets(dir.path()).open();
    World world = make(library.get());
    spawn(world, bodyOf(kSheet, MotionType::Static), {});
    RigidBody hull = bodyOf(kHull);
    hull.shapeScale = {0.5F, 2.0F, 1.0F};
    const Entity box = spawn(world, hull, {0.0, 2.0, 0.0});
    run(world, 180);
    CHECK(positionOf(world, box).y == doctest::Approx(1.0).epsilon(0.02));
    CHECK(below(world, 0.4).user == box.packed());
    const kagami::physics::QueryHit beside = below(world, 0.6);
    CHECK(beside.user != box.packed());
    CHECK(beside.position.y == doctest::Approx(0.0));
}

TEST_CASE("collider bodies outside the documented limits are rejected and not journaled") {
    const ScratchDir dir("collision");
    const auto library = CollisionAssets(dir.path()).open();
    World world = make(library.get());

    CHECK(errorOf(world, {.shape = ShapeKind::Collider}).contains("needs a collider"));
    CHECK(errorOf(world, {.shape = ShapeKind::Box, .collider = kHull}).contains("only it"));
    CHECK(errorOf(world, {.shapeScale = {2.0F, 1.0F, 1.0F}}).contains("shapeScale"));
    RigidBody scaled = bodyOf(kHull);
    for (const Vec3& scale :
         {Vec3{0.0F, 1.0F, 1.0F}, Vec3{-1.0F, 1.0F, 1.0F}, Vec3{1.0F, 2000.0F, 1.0F}}) {
        scaled.shapeScale = scale;
        CHECK(errorOf(world, scaled).contains("shapeScale"));
    }
    RigidBody vast = bodyOf(kSheet, MotionType::Static);
    vast.shapeScale = {1000.0F, 1.0F, 1.0F}; // 20 km
    CHECK(errorOf(world, vast).contains("must measure"));

    CHECK(errorOf(world, bodyOf(kSheet)).contains("no inside"));
    RigidBody sensor = bodyOf(kSheet, MotionType::Static);
    sensor.role = BodyRole::Sensor;
    CHECK(errorOf(world, sensor).contains("no inside"));

    CHECK(errorOf(world, bodyOf(kNoPhysics)).contains("not in the manifest"));
    CHECK(errorOf(world, bodyOf(kIce)).contains("wrong type"));
    const std::string dangling = errorOf(world, bodyOf(kDangling));
    CHECK(dangling.contains(toString(kDangling)));
    CHECK(dangling.contains(toString(kNoPhysics)));
    CHECK(errorOf(world, {.material = kHull}).contains("wrong type"));
    CHECK(world.journal().empty());

    World bare = make(nullptr);
    CHECK(errorOf(bare, bodyOf(kHull)).contains("no simulation library"));
    CHECK(errorOf(bare, {.material = kIce}).contains("no simulation library"));
}

TEST_CASE("a body's material replaces its friction, and a collider's slots come first") {
    const ScratchDir dir("collision");
    const auto library = CollisionAssets(dir.path()).open();
    World world = make(library.get());
    const RigidBody crate{.halfExtents = {0.5F, 0.5F, 0.5F}, .friction = 1.0F};
    RigidBody slope = bodyOf(kSheet, MotionType::Static);
    slope.friction = 1.0F;
    CHECK(slide(world, slope, crate) == doctest::Approx(0.0).epsilon(0.02));
    // Free fall along 15 degrees covers 1.27 m in the first second, 1.23 m of it along X.
    RigidBody iced = slope;
    iced.material = kIce;
    CHECK(slide(world, iced, crate) > 1.1);
    RigidBody slotted = slope;
    slotted.collider = kIceSheet;
    slotted.material = kRubber;
    CHECK(slide(world, slotted, crate) > 1.1);
}

TEST_CASE("rollback and sessions restore worlds with cooked colliders exactly") {
    const ScratchDir dir("collision");
    const auto library = CollisionAssets(dir.path()).open();
    auto jobs = JobSystem::create({.workerCount = 4});
    REQUIRE(jobs.has_value());
    World world = make(library.get());
    spawn(world, bodyOf(kIceSheet, MotionType::Static), {});
    std::vector<Entity> boxes;
    for (int i = 0; i < 6; ++i) {
        RigidBody hull = bodyOf(kHull);
        hull.material = i % 2 == 0 ? kRubber : Guid{};
        hull.shapeScale = {1.0F, 1.0F, 1.0F + (0.1F * static_cast<float>(i))};
        boxes.push_back(spawn(world, hull, {0.2 * i, 0.6 + (1.1 * i), 0.0}));
    }
    run(world, 30);

    const Session base{.start = world.snapshot()};
    // The colliders, the slot material and the body material, sorted; kSheet is unused.
    REQUIRE(base.start.assets.size() == 4);
    CHECK(base.start.assets[0].guid == kHull);
    CHECK(base.start.assets[1].guid == kIceSheet);
    CHECK(base.start.assets[2].guid == kIce);
    CHECK(base.start.assets[3].guid == kRubber);

    const std::uint64_t before = world.stateHash();
    REQUIRE(world.begin());
    RigidBody changed = bodyOf(kHull);
    changed.shapeScale = {2.0F, 1.0F, 1.0F};
    REQUIRE(world.apply(SetRigidBody{.entity = boxes[1], .body = changed}));
    REQUIRE(world.apply(RemoveEntity{.entity = boxes[0]}));
    REQUIRE(world.rollback());
    CHECK(world.stateHash() == before);

    Session session = base;
    for (int tick = 0; tick < 120; ++tick) {
        if (tick == 20) {
            REQUIRE(world.apply(SetRigidBody{.entity = boxes[2], .body = changed}));
        }
        world.tick();
        session.hashes.push_back(world.stateHash());
    }
    session.journal = world.journal();
    const std::vector<std::byte> bytes = writeSession(session);
    const auto read = readSession(bytes);
    REQUIRE(read.has_value());
    CHECK(writeSession(*read) == bytes);
    // A library that has loaded nothing yet, as in another process.
    const auto fresh = CollisionAssets(dir.path()).open();
    const auto replayed =
        World::replay(read->start, read->journal, read->hashes.size(), jobs->get(), fresh.get());
    REQUIRE(replayed.has_value());
    CHECK(*replayed == session.hashes);

    // The same scene without its assets, or with others.
    const auto bare = World::create(read->start);
    REQUIRE_FALSE(bare.has_value());
    CHECK(bare.error().message.contains("simulation library"));
    const ScratchDir other("collision");
    const auto edited = CollisionAssets(other.path(), 0.1F).open();
    const auto stale = World::create(read->start, nullptr, edited.get());
    REQUIRE_FALSE(stale.has_value());
    CHECK(stale.error().message.contains(toString(kIce)));
    CHECK(stale.error().message.contains("changed since the snapshot"));
}

TEST_CASE("contact events name entities and their materials, and roll back with the world") {
    const ScratchDir dir("collision");
    const auto library = CollisionAssets(dir.path()).open();
    World world = make(library.get());
    const Entity ground = spawn(world, bodyOf(kIceSheet, MotionType::Static), {});
    RigidBody hull = bodyOf(kHull);
    hull.material = kRubber;
    hull.reportContacts = 1;
    const Entity box = spawn(world, hull, {0.0, 1.0, 0.0});
    const auto event = [&] {
        REQUIRE(world.contacts().size() == 1);
        const physics::ContactEvent only = world.contacts().front();
        CHECK(entityFromPacked(only.a) == ground);
        CHECK(entityFromPacked(only.b) == box);
        return only;
    };
    while (world.contacts().empty()) {
        world.tick();
    }
    CHECK(event().phase == physics::ContactPhase::Enter);
    CHECK(event().impulse > 0.0F);
    CHECK(event().materialA == kIce);
    CHECK(event().materialB == kRubber);
    run(world, 200);

    const std::uint64_t before = world.stateHash();
    const physics::ContactEvent resting = event();
    REQUIRE(world.begin());
    REQUIRE(world.apply(RemoveEntity{.entity = ground}));
    REQUIRE(world.rollback());
    CHECK(world.stateHash() == before);
    CHECK(event() == resting);

    // An edited body is the same entity, so the pair goes on.
    hull.material = Guid{};
    REQUIRE(world.apply(SetRigidBody{.entity = box, .body = hull}));
    world.tick();
    CHECK(event().phase == physics::ContactPhase::Stay);
    CHECK(event().materialB == Guid{});
    REQUIRE(world.apply(RemoveEntity{.entity = box}));
    world.tick();
    CHECK(event().phase == physics::ContactPhase::Exit);
    world.tick();
    CHECK(world.contacts().empty());

    hull.reportContacts = 2;
    CHECK(errorOf(world, hull).contains("reportContacts"));
}

TEST_CASE("a snapshot brings the surfaces of contacts whose bodies are gone") {
    const ScratchDir dir("collision");
    const auto library = CollisionAssets(dir.path()).open();
    World world = make(library.get());
    spawn(world, bodyOf(kIceSheet, MotionType::Static), {});
    RigidBody hull = bodyOf(kHull);
    hull.material = kRubber;
    hull.reportContacts = 1;
    const Entity box = spawn(world, hull, {0.0, 1.0, 0.0});
    while (world.contacts().empty()) {
        world.tick();
    }
    REQUIRE(world.apply(RemoveEntity{.entity = box}));
    REQUIRE(world.contacts().front().materialB == kRubber);
    const Snapshot snapshot = world.snapshot();
    const auto fresh = CollisionAssets(dir.path()).open();
    const auto resumed = World::create(snapshot, nullptr, fresh.get());
    REQUIRE(resumed.has_value());
    CHECK(fresh->surfaceName(kRubber) == "rubber");
    CHECK(resumed->stateHash() == world.stateHash());
}

TEST_CASE("cooked colliders and materials round-trip and reject other versions") {
    const CookedColliderFile collider{.materials = {kIce, Guid{}},
                                      .stream = {std::byte{1}, std::byte{2}}};
    std::vector<std::byte> bytes = writeCookedCollider(collider);
    const auto read = readCookedCollider(bytes);
    REQUIRE(read.has_value());
    CHECK(read->materials == collider.materials);
    CHECK(read->stream == collider.stream);
    CHECK_FALSE(readCookedCollider(std::span(bytes).first(20)).has_value());
    CHECK_FALSE(readCookedPhysicsMaterial(bytes).has_value());
    std::vector<std::byte> older = bytes;
    older[4] ^= std::byte{1}; // FileHeader::version
    CHECK_FALSE(readCookedCollider(older).has_value());
    bytes[8] ^= std::byte{1}; // ColliderHeader::format
    const auto foreign = readCookedCollider(bytes);
    REQUIRE_FALSE(foreign.has_value());
    CHECK(foreign.error().message.contains("another version of the physics engine"));

    cooked::PhysicsMaterial material{.friction = 0.25F, .restitution = 0.75F};
    material.surface = {'w', 'o', 'o', 'd'};
    const auto same = readCookedPhysicsMaterial(writeCookedPhysicsMaterial(material));
    REQUIRE(same.has_value());
    CHECK(same->friction == 0.25F);
    CHECK(same->restitution == 0.75F);
    CHECK(same->surface == material.surface);
    material.restitution = 1.5F;
    CHECK_FALSE(readCookedPhysicsMaterial(writeCookedPhysicsMaterial(material)).has_value());
}

} // namespace kagami::runtime
