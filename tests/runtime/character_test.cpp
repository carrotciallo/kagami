// SPDX-License-Identifier: Apache-2.0
// Characters through the runtime (docs/physics.md §5): bodies, resizing, facing, state, rollback.
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

Entity spawn(World& world, const SpawnEntity& command) {
    const auto result = world.apply(command);
    REQUIRE(result.has_value());
    return result.value_or(CommandResult{}).entity;
}

void steer(World& world, Entity character, const CharacterInput& input) {
    REQUIRE(world.apply(SetCharacterInput{.entity = character, .input = input}).has_value());
}

void run(World& world, int ticks) {
    for (int i = 0; i < ticks; ++i) {
        world.tick();
    }
}

CharacterState stateOf(const World& world, Entity character) {
    const auto state = world.characterState(character);
    REQUIRE(state.has_value());
    return state.value_or(CharacterState{});
}

/// A floor, a beam 1.2 m above it from x = 1 to 3, a sensor behind the beam and a character at the
/// origin.
struct Course {
    World world;
    Entity floor;
    Entity sensor;
    Entity character;
};

Course makeCourse() {
    auto created = World::create(Registry{});
    REQUIRE(created.has_value());
    created->setJournaling(true);
    Course course{.world = std::move(*created), .floor = {}, .sensor = {}, .character = {}};
    World& world = course.world;
    const auto box = [](const Vec3& halfExtents) {
        return RigidBody{.motion = MotionType::Static, .halfExtents = halfExtents};
    };
    course.floor = spawn(world, {.name = "floor",
                                 .rigidBody = box({40.0F, 0.5F, 40.0F}),
                                 .transform = {.position = {0.0, -0.5, 0.0}}});
    spawn(world, {.name = "beam",
                  .rigidBody = box({1.0F, 0.5F, 2.0F}),
                  .transform = {.position = {2.0, 1.7, 0.0}}});
    RigidBody sensor = box({0.5F, 1.0F, 1.0F});
    sensor.role = BodyRole::Sensor;
    course.sensor = spawn(
        world, {.name = "sensor", .rigidBody = sensor, .transform = {.position = {5.0, 1.0, 0.0}}});
    course.character = spawn(world, {.name = "walker", .character = Character{}, .transform = {}});
    return course;
}

} // namespace

TEST_CASE("a character crouches, turns and stands up through CharacterInput") {
    Course course = makeCourse();
    World& world = course.world;
    steer(world, course.character,
          {.velocity = {2.0F, 0.0F, 0.0F}, .facing = {3.0F, 1.0F, 0.0F}, .halfHeight = 0.2F});
    run(world, 60);
    const auto* transform = world.registry().get<Transform>(course.character);
    CHECK(transform->position.x == doctest::Approx(2.0).epsilon(0.05));
    const Vec3 forward = rotate(transform->rotation, {0.0F, 0.0F, -1.0F});
    CHECK(forward.x == doctest::Approx(1.0F));

    steer(world, course.character, {}); // Asks to stand up, under the beam.
    run(world, 10);
    const CharacterState under = stateOf(world, course.character);
    CHECK(under.halfHeight == 0.2F);
    CHECK(under.ground == physics::GroundState::OnGround);
    CHECK(under.groundEntity == course.floor);
    CHECK(under.groundNormal.y == doctest::Approx(1.0F));
    CHECK(rotate(transform->rotation, {0.0F, 0.0F, -1.0F}).x == doctest::Approx(1.0F));

    // A rollback keeps the crouch, which the components do not describe.
    const Snapshot start = world.snapshot();
    auto resumed = World::create(start);
    REQUIRE(resumed.has_value());
    CHECK(resumed->stateHash() == world.stateHash());
    CHECK(stateOf(*resumed, course.character).halfHeight == 0.2F);

    int enters = 0;
    int exits = 0;
    steer(world, course.character, {.velocity = {2.0F, 0.0F, 0.0F}});
    steer(*resumed, course.character, {.velocity = {2.0F, 0.0F, 0.0F}});
    std::vector<std::uint64_t> hashes;
    for (int i = 0; i < 150; ++i) {
        world.tick();
        resumed->tick();
        REQUIRE(resumed->stateHash() == world.stateHash());
        hashes.push_back(world.stateHash());
        for (const physics::ContactEvent& event : world.contacts()) {
            CHECK(entityFromPacked(event.a) == course.sensor);
            CHECK(entityFromPacked(event.b) == course.character);
            enters += event.phase == physics::ContactPhase::Enter ? 1 : 0;
            exits += event.phase == physics::ContactPhase::Exit ? 1 : 0;
        }
    }
    CHECK(stateOf(world, course.character).halfHeight == 0.6F);
    CHECK(enters == 1);
    CHECK(exits == 1);
    const auto replayed = World::replay(start, world.journal(), hashes.size());
    REQUIRE(replayed.has_value());
    CHECK(replayed.value_or(std::vector<std::uint64_t>{}) == hashes);
}

TEST_CASE("queries report characters, and the physics ids survive their removal") {
    Course course = makeCourse();
    World& world = course.world;
    const auto below = [&world](const kagami::physics::QueryFilter& filter) {
        const auto hit =
            world.physicsWorld().castRay({0.0, 5.0, 0.0}, {0.0F, -1.0F, 0.0F}, 10.0, filter);
        REQUIRE((hit.has_value() && hit->has_value()));
        return entityFromPacked(hit->value_or(kagami::physics::QueryHit{}).user);
    };
    CHECK(below({}) == course.character);
    CHECK(below({.characters = false}) == course.floor);
    CHECK(
        world
            .overlapShape({.halfExtents = {0.1F, 0.1F, 0.1F}}, {.position = {0.0, 1.0, 0.0}}, 0.01F)
            .value_or(std::vector<Entity>{}) == std::vector{course.character});

    REQUIRE(world.begin().has_value());
    REQUIRE(world.apply(RemoveEntity{.entity = course.character}).has_value());
    CHECK(below({}) == course.floor);
    // It takes the slot of the character's body.
    const Entity crate = spawn(
        world,
        {.name = "crate", .rigidBody = RigidBody{}, .transform = {.position = {0.0, 0.5, 0.0}}});
    CHECK(below({}) == crate);
    CHECK_FALSE(world.characterState(crate).has_value());
    REQUIRE(world.rollback().has_value());
    CHECK(below({}) == course.character);

    REQUIRE(world
                .apply(SetTransform{.entity = course.character,
                                    .transform = {.position = {-5.0, 0.0, 0.0}}})
                .has_value());
    CHECK(below({}) == course.floor);
}

TEST_CASE("invalid character options are rejected") {
    Course course = makeCourse();
    World& world = course.world;
    const std::uint64_t before = world.stateHash();
    constexpr float kNan = std::numeric_limits<float>::quiet_NaN();
    for (const CharacterInput& input :
         {CharacterInput{.facing = {kNan, 0.0F, 0.0F}}, CharacterInput{.halfHeight = -0.5F},
          CharacterInput{.halfHeight = kNan}, CharacterInput{.halfHeight = 1e-6F},
          CharacterInput{.halfHeight = 1e6F}, CharacterInput{.velocity = {1e18F, 0.0F, 0.0F}},
          CharacterInput{.jumpSpeed = 1e18F}}) {
        CHECK_FALSE(
            world.apply(SetCharacterInput{.entity = course.character, .input = input}).has_value());
    }
    CHECK_FALSE(world.apply(SpawnEntity{.name = "bad", .character = Character{.reportContacts = 2}})
                    .has_value());
    CHECK(world.stateHash() == before);
}

} // namespace kagami::runtime
