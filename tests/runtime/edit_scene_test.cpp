// SPDX-License-Identifier: Apache-2.0
// The command EditScene (docs/data_model.md §2).
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

template <typename T>
std::vector<std::byte> bytesOf(const T& value) {
    const auto bytes = std::as_bytes(std::span(&value, 1));
    return {bytes.begin(), bytes.end()};
}
template <typename T>
ComponentEdit put(Entity entity, const T& value) {
    return {.entity = entity, .component = kComponentId<T>, .value = bytesOf(value)};
}
template <typename T>
ComponentEdit drop(Entity entity) {
    return {.entity = entity, .component = kComponentId<T>};
}

constexpr RigidBody kFalling{.motion = MotionType::Dynamic};
constexpr Transform kHigh{.position = {0.0, 3.0, 0.0}};

/// A floor, a body above it, and a light that a joint and a rig refer past.
Registry course() {
    Registry scene;
    const Entity floor = scene.create();
    const Entity body = scene.create();
    const Entity lamp = scene.create();
    scene.set(floor, Transform{});
    scene.set(floor, RigidBody{});
    scene.set(body, kHigh);
    scene.set(body, kFalling);
    scene.set(lamp, Transform{.position = {1.0, 2.0, 3.0}});
    scene.set(lamp, Light{.kind = LightKind::Sun});
    scene.set(lamp, Joint{.a = body,
                          .b = floor,
                          .kind = JointKind::Distance,
                          .limitMin = 1.0F,
                          .limitMax = 5.0F});
    scene.set(lamp, Persistent{.key = 7});
    return scene;
}

World make(Registry scene) {
    auto world = World::create(std::move(scene));
    REQUIRE_MESSAGE(world.has_value(), (world ? "" : world.error().message));
    world->setJournaling(true);
    return std::move(*world);
}

/// Makes course() in an empty world.
EditScene building(const World& world) {
    const Registry scene = course();
    EditScene edit{.created = scene.size()};
    for (const Entity from : scene.entities()) {
        const Entity to = world.registry().upcoming(from.index());
        for (std::uint32_t id = 0; id < kComponentCount; ++id) {
            if (const void* value = scene.component(from, id); value != nullptr) {
                const std::span bytes(static_cast<const std::byte*>(value),
                                      kComponents[id].info->size);
                edit.components.push_back(
                    {.entity = to, .component = id, .value = {bytes.begin(), bytes.end()}});
            }
        }
    }
    return edit;
}

TEST_CASE("EditScene: a world built by one edit is the one that loads") {
    World edited = make({});
    REQUIRE(edited.apply(building(edited)).has_value());
    World loaded = make(course());
    CHECK(edited.stateHash() == loaded.stateHash());
    for (int i = 0; i < 90; ++i) {
        edited.tick();
        loaded.tick();
    }
    CHECK(edited.stateHash() == loaded.stateHash());
}

TEST_CASE("EditScene: an edit that breaks a rule leaves no trace") {
    World world = make(course());
    const Entity floor = world.registry().entityAt(0);
    const Entity lamp = world.registry().entityAt(2);
    const Entity next = world.registry().upcoming(0);
    const std::uint64_t before = world.stateHash();
    const std::uint64_t revision = world.revision();
    const auto refused = [&](EditScene edit) {
        // A part that would do on its own.
        edit.components.insert(edit.components.begin(), put(floor, kHigh));
        const bool failed = !world.apply(edit).has_value();
        return failed && world.stateHash() == before && world.revision() == revision;
    };
    CHECK(refused({.created = 1, .components = {put(next, Light{.kind = LightKind::Sun})}}));
    CHECK(refused({.created = 1, .components = {put(next, Persistent{.key = 7})}}));
    CHECK(refused({.created = 1, .components = {put(next, RigidBody{})}})); // Without a place.
    CHECK(refused({.components = {put(next, Transform{})}}));               // Not there.
    CHECK(refused({.components = {put(floor, PreviousTransform{})}}));
    CHECK(refused({.components = {{.entity = floor, .component = kComponentCount}}}));
    CHECK(refused({.components = {{.entity = floor, .component = 0, .value = {std::byte{1}}}}}));
    CHECK(refused({.components = {put(floor, Transform{.scale = {0.0F, 1.0F, 1.0F}})}}));
    CHECK(refused({.resources = {{.resource = kResourceId<Fog>, .value = {}}}}));
    CHECK(refused(
        {.resources = {{.resource = kResourceId<Fog>, .value = bytesOf(Fog{.density = -1.0F})}}}));
    CHECK(refused({.resources = {{.resource = kResourceId<Level>, .value = bytesOf(Level{})}}}));
    CHECK(refused({.removed = {lamp, next}}));

    // In place of what goes in the same edit.
    CHECK(world.apply(EditScene{
        .created = 1,
        .components = {put(next, Light{.kind = LightKind::Sun}), put(next, Persistent{.key = 7})},
        .removed = {lamp}}));
    CHECK_FALSE(world.registry().alive(lamp));
}

TEST_CASE("EditScene: physics follows components that come, change and go") {
    World world = make(course());
    const Entity floor = world.registry().entityAt(0);
    const Entity body = world.registry().entityAt(1);
    const Entity lamp = world.registry().entityAt(2);
    const auto height = [&] { return world.registry().get<Transform>(body)->position.y; };

    REQUIRE(world.apply(EditScene{.components = {drop<RigidBody>(body), drop<Joint>(lamp)}}));
    world.tick();
    CHECK(height() == 3.0);
    CHECK(world.physicsWorld().bodyCount() == 1);

    REQUIRE(world.apply(EditScene{.components = {put(body, kFalling)}}));
    for (int i = 0; i < 20; ++i) {
        world.tick();
    }
    CHECK(height() < 2.8);
    REQUIRE(world.apply(EditScene{.components = {put(body, kHigh)}}));
    CHECK(height() == 3.0);
    CHECK(world.renderTransform(body).position.y == 3.0); // Nothing to interpolate.

    REQUIRE(world.apply(
        EditScene{.components = {put(lamp, Joint{.a = body, .b = floor})}, .removed = {floor}}));
    CHECK_FALSE(world.registry().get<Joint>(lamp)->a.isValid());
    REQUIRE(world.apply(EditScene{.components = {drop<RigidBody>(body), put(body, Character{})}}));
    CHECK(world.characterState(body).has_value());
    REQUIRE(world.apply(EditScene{.removed = {body}}));
    CHECK(world.physicsWorld().bodyCount() == 0);
}

TEST_CASE("EditScene: a session replays it") {
    World world = make({});
    Session session{.start = world.snapshot()};
    REQUIRE(world.apply(building(world)));
    REQUIRE(world.apply(EditScene{
        .components = {drop<Light>(world.registry().entityAt(2))},
        .resources = {{.resource = kResourceId<Camera>, .value = bytesOf(Camera{.ev100 = 3.0F})}},
        .removed = {world.registry().entityAt(0)}}));
    for (int i = 0; i < 30; ++i) {
        world.tick();
        session.hashes.push_back(world.stateHash());
    }
    session.journal = world.journal();
    const auto read = readSession(writeSession(session));
    REQUIRE(read.has_value());
    const auto hashes = World::replay(read->start, read->journal, 30);
    REQUIRE(hashes.has_value());
    CHECK(*hashes == session.hashes);
}

} // namespace
} // namespace kagami::runtime
