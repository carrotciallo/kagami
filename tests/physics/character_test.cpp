// SPDX-License-Identifier: Apache-2.0
// Characters among bodies, sensors and each other (docs/physics.md §5, gate P-character of §9).
#include <kagami/core/binary_io.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/physics/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace physics = kagami::physics;
using kagami::Guid;
using kagami::Vec3;
using kagami::Vec3d;
using physics::ContactEvent;
using physics::ContactPhase;
using physics::GroundState;

namespace {

constexpr float kDt = 1.0F / 60.0F;
constexpr Guid kStone{.high = 1, .low = 1};
constexpr std::uint64_t kFloor = 1;
constexpr std::uint64_t kWalker = 50;

physics::World makeWorld(kagami::JobSystem* jobs = nullptr) {
    auto world = physics::World::create({}, jobs);
    REQUIRE(world.has_value());
    return std::move(*world);
}

physics::BodyId add(physics::World& world, const physics::BodyDesc& desc) {
    const auto added = world.addBody(desc);
    REQUIRE(added.has_value());
    return added.value_or(physics::BodyId{});
}

physics::CharacterId add(physics::World& world, const physics::CharacterDesc& desc) {
    const auto added = world.addCharacter(desc);
    REQUIRE(added.has_value());
    return added.value_or(physics::CharacterId{});
}

physics::BodyDesc block(std::uint64_t user, const Vec3d& position, const Vec3& halfExtents) {
    return {.shape = {.halfExtents = halfExtents},
            .motion = physics::Motion::Static,
            .pose = {.position = position},
            .surface = {.material = kStone},
            .user = user};
}

/// Its top is the ground, y = 0.
physics::BodyDesc floorBody() {
    return block(kFloor, {0.0, -0.5, 0.0}, {50.0F, 0.5F, 50.0F});
}

physics::CharacterDesc walker(double x, std::uint64_t user = kWalker) {
    return {.pose = {.position = {x, 0.0, 0.0}}, .user = user};
}

struct Count {
    int enter = 0;
    int stay = 0;
    int exit = 0;
};

/// Steps with the same move and counts the events that involve `user`.
Count run(physics::World& world, int ticks, const physics::CharacterMove& move,
          std::uint64_t user) {
    Count count;
    for (int tick = 0; tick < ticks; ++tick) {
        REQUIRE(world.step(kDt, std::array{move}).has_value());
        for (const ContactEvent& event : world.contacts()) {
            if (event.a == user || event.b == user) {
                count.enter += event.phase == ContactPhase::Enter ? 1 : 0;
                count.stay += event.phase == ContactPhase::Stay ? 1 : 0;
                count.exit += event.phase == ContactPhase::Exit ? 1 : 0;
            }
        }
    }
    return count;
}

/// Height of whatever a ray meets on its way down to the ground at (x, 0).
double heightAt(const physics::World& world, double x) {
    const auto hit = world.castRay({x, 10.0, 0.0}, {0.0F, -1.0F, 0.0F}, 20.0);
    REQUIRE((hit.has_value() && hit->has_value()));
    return hit->value_or(physics::QueryHit{}).position.y;
}

std::vector<std::byte> state(const physics::World& world) {
    kagami::BinaryWriter out;
    world.saveState(out);
    return out.take();
}

} // namespace

TEST_CASE("P-character: a sensor reports a character that walks through it") {
    for (const physics::Motion motion : {physics::Motion::Static, physics::Motion::Kinematic}) {
        CAPTURE(static_cast<int>(motion));
        physics::World world = makeWorld();
        add(world, floorBody());
        physics::BodyDesc gate = block(2, {2.0, 1.0, 0.0}, {0.5F, 1.0F, 1.0F});
        gate.motion = motion;
        gate.role = physics::Role::Sensor;
        add(world, gate);
        const physics::CharacterId id = add(world, walker(0.0));
        const physics::CharacterMove move{.id = id, .velocity = {2.0F, 0.0F, 0.0F}};
        const Count inside = run(world, 60, move, 2);
        CHECK(inside.enter == 1);
        CHECK(inside.stay > 10);
        CHECK(inside.exit == 0);
        REQUIRE(world.contacts().size() == 1);
        const ContactEvent& event = world.contacts().front();
        CHECK(event.sensor);
        CHECK(event.b == kWalker);
        CHECK(event.bodyB == world.characterBody(id));
        const Count outside = run(world, 60, move, 2);
        CHECK(outside.enter == 0);
        CHECK(outside.exit == 1);
    }
}

TEST_CASE("P-character: bodies and queries meet a character") {
    physics::World world = makeWorld();
    add(world, floorBody());
    const physics::CharacterId id = add(world, walker(0.0));
    run(world, 10, {.id = id}, 0);
    CHECK(heightAt(world, 0.0) == doctest::Approx(1.8).epsilon(0.02));
    std::array<std::uint64_t, 4> found{};
    const auto total = world.overlapShape({.halfExtents = {0.2F, 0.2F, 0.2F}},
                                          {.position = {0.0, 1.0, 0.0}}, 0.01F, {}, found);
    CHECK(total.value_or(0) == 1);
    CHECK(found[0] == kWalker);
    CHECK(world
              .overlapShape({.halfExtents = {0.2F, 0.2F, 0.2F}}, {.position = {0.0, 1.0, 0.0}},
                            0.01F, {.characters = false}, {})
              .value_or(1) == 0);

    // A ball does not fly through it, and the event belongs to the pair.
    const physics::BodyId ball =
        add(world, {.shape = {.type = physics::ShapeType::Sphere, .radius = 0.15F},
                    .pose = {.position = {-3.0, 1.0, 0.0}},
                    .linearVelocity = {8.0F, 0.0F, 0.0F},
                    .gravityFactor = 0.0F,
                    .user = 3,
                    .reportContacts = true});
    float impulse = 0.0F;
    int enters = 0;
    for (int tick = 0; tick < 90; ++tick) {
        REQUIRE(world.step(kDt, {}).has_value());
        for (const ContactEvent& event : world.contacts()) {
            CHECK(event.a == 3);
            CHECK(event.b == kWalker);
            enters += event.phase == ContactPhase::Enter ? 1 : 0;
            impulse = std::max(impulse, event.impulse);
        }
    }
    // Jolt lets a dynamic body push a character along.
    CHECK(world.bodyState(ball).pose.position.x < world.characterPose(id).position.x - 0.4);
    CHECK(enters >= 1);
    CHECK(impulse > 50.0F); // 14 kg at 8 m/s against 70 kg: 94 N s.
}

TEST_CASE("P-character: characters block each other") {
    physics::World world = makeWorld();
    add(world, floorBody());
    physics::CharacterDesc left = walker(-1.5, 50);
    left.reportContacts = true;
    const std::array ids{add(world, left), add(world, walker(1.5, 51))};
    int enters = 0;
    int exits = 0;
    double closest = 10.0;
    for (int tick = 0; tick < 180; ++tick) {
        REQUIRE(
            world
                .step(kDt,
                      std::array{physics::CharacterMove{.id = ids[0], .velocity = {3.0F, 0, 0}},
                                 physics::CharacterMove{.id = ids[1], .velocity = {-2.0F, 0, 0}}})
                .has_value());
        closest = std::min(closest, world.characterPose(ids[1]).position.x -
                                        world.characterPose(ids[0]).position.x);
        for (const ContactEvent& event : world.contacts()) {
            if (event.a == 50 && event.b == 51) {
                enters += event.phase == ContactPhase::Enter ? 1 : 0;
                exits += event.phase == ContactPhase::Exit ? 1 : 0;
                CHECK(event.normal.x > 0.9F);
            }
        }
    }
    CHECK(closest > 0.6 - 0.02); // Two radii less the gate's 2 cm.
    CHECK(closest < 0.7);
    CHECK(enters == 1);
    CHECK(exits == 0);
    // Neither pushed the other away from where they met.
    CHECK(std::abs(world.characterPose(ids[0]).position.x) < 0.6);
}

TEST_CASE("P-character: a crouched character stands up only where there is room") {
    physics::World world = makeWorld();
    add(world, floorBody());
    // From x = 1 to 3, its underside at 1.2 m: too low for 1.8 m, high enough for 1 m.
    add(world, block(2, {2.0, 1.7, 0.0}, {1.0F, 0.5F, 2.0F}));
    const physics::CharacterId id = add(world, walker(0.0));
    physics::CharacterMove move{.id = id, .velocity = {2.0F, 0.0F, 0.0F}};
    run(world, 60, move, 0);
    CHECK(world.characterPose(id).position.x < 0.75); // Too tall to go under.

    move.halfHeight = 0.2F;
    run(world, 60, move, 0);
    CHECK(world.characterState(id).halfHeight == 0.2F);
    const double under = world.characterPose(id).position.x;
    CHECK(under > 1.5);
    CHECK(under < 2.8);
    CHECK(std::abs(world.characterPose(id).position.y) < 0.01);

    move.halfHeight = 0.0F; // The size of its CharacterDesc.
    move.velocity = {};
    run(world, 30, move, 0);
    CHECK(world.characterState(id).halfHeight == 0.2F);
    CHECK(std::abs(world.characterPose(id).position.y) < 0.01);

    move.velocity = {2.0F, 0.0F, 0.0F};
    for (int tick = 0; tick < 90; ++tick) {
        REQUIRE(world.step(kDt, std::array{move}).has_value());
        const double x = world.characterPose(id).position.x;
        const bool tall = world.characterState(id).halfHeight == 0.6F;
        CHECK((tall ? x > 3.0 : x < 3.36));
    }
    CHECK(world.characterState(id).halfHeight == 0.6F);
    CHECK(heightAt(world, world.characterPose(id).position.x) ==
          doctest::Approx(1.8).epsilon(0.02));
}

TEST_CASE("P-character: a character turns to its facing and keeps it") {
    physics::World world = makeWorld();
    add(world, floorBody());
    const physics::CharacterId id = add(world, walker(0.0));
    for (const Vec3& facing :
         {Vec3{0.0F, 0.0F, -1.0F}, Vec3{0.0F, 5.0F, 2.0F}, Vec3{3.0F, 0.0F, 0.0F},
          Vec3{-1e-20F, 0.0F, 1e-20F}, Vec3{-1e30F, -7.0F, -1e30F}, Vec3{1e-9F, 0.0F, 1.0F}}) {
        REQUIRE(world.step(kDt, std::array{physics::CharacterMove{.id = id, .facing = facing}})
                    .has_value());
        REQUIRE(world
                    .step(kDt, std::array{physics::CharacterMove{.id = id,
                                                                 .facing = {0.0F, 1.0F, 0.0F}}})
                    .has_value());
        const kagami::Quat rotation = world.characterPose(id).rotation;
        CHECK(rotation.x == 0.0F);
        CHECK(rotation.z == 0.0F);
        const Vec3 forward = rotate(rotation, {0.0F, 0.0F, -1.0F});
        const double length = std::hypot(double{facing.x}, double{facing.z});
        CHECK(forward.x == doctest::Approx(facing.x / length).epsilon(1e-6));
        CHECK(forward.z == doctest::Approx(facing.z / length).epsilon(1e-6));
    }
}

TEST_CASE("ground and wall contacts of a character last as long as it touches") {
    physics::World world = makeWorld();
    add(world, floorBody());
    const physics::BodyDesc wall = block(2, {4.0, 2.0, 0.0}, {0.5F, 2.0F, 20.0F});
    add(world, wall);
    physics::CharacterDesc desc = walker(0.0);
    desc.pose.position.y = 1.0;
    desc.reportContacts = true;
    const physics::CharacterId id = add(world, desc);
    float speed = 0.0F;
    while (world.contacts().empty()) {
        REQUIRE(world.step(kDt, {}).has_value());
        speed = -world.characterState(id).velocity.y;
    }
    const ContactEvent landing = world.contacts().front();
    CHECK(landing.phase == ContactPhase::Enter);
    CHECK(landing.a == kFloor);
    CHECK(landing.b == kWalker);
    CHECK(landing.materialA == kStone);
    CHECK(landing.materialB == Guid{});
    CHECK(landing.normal.y == doctest::Approx(1.0F));
    CHECK(std::abs(landing.point.y) < 0.01);
    CHECK(speed > 4.0F);
    CHECK(landing.impulse == doctest::Approx(70.0F * speed).epsilon(0.01));

    // Standing, walking, and sliding along the wall.
    const Count standing = run(world, 120, {.id = id}, kFloor);
    CHECK(standing.stay == 120);
    CHECK(standing.enter + standing.exit == 0);
    const Count walking = run(world, 60, {.id = id, .velocity = {2.0F, 0.0F, 1.0F}}, kFloor);
    CHECK(walking.stay == 60);
    CHECK(run(world, 60, {.id = id, .velocity = {2.0F, 0.0F, 1.0F}}, 2).enter == 1);
    const Count sliding = run(world, 120, {.id = id, .velocity = {2.0F, 0.0F, 1.0F}}, 2);
    CHECK(sliding.stay == 120);

    // A jump leaves the ground once.
    const Count jump = run(world, 10, {.id = id, .jumpSpeed = 4.0F}, kFloor);
    CHECK(jump.exit == 1);
    CHECK(jump.enter == 0);
}

TEST_CASE("characterState describes the ground") {
    physics::World world = makeWorld();
    const physics::BodyId floor = add(world, floorBody());
    const physics::CharacterId id = add(world, walker(0.0));
    run(world, 30, {.id = id}, 0);
    const physics::CharacterState standing = world.characterState(id);
    CHECK(standing.ground == GroundState::OnGround);
    CHECK(standing.groundBody == floor);
    CHECK(standing.groundNormal.y == doctest::Approx(1.0F));
    CHECK(standing.groundMaterial == kStone);
    CHECK(standing.halfHeight == 0.6F);

    world.removeBody(floor);
    CHECK_FALSE(world.characterState(id).groundBody.isValid());
    CHECK(world.characterState(id).groundMaterial == Guid{});
    run(world, 5, {.id = id}, 0);
    const physics::CharacterState falling = world.characterState(id);
    CHECK(falling.ground == GroundState::InAir);
    CHECK(falling.groundNormal == Vec3{});
    CHECK(falling.velocity.y < -0.5F);
}

TEST_CASE("a crate that sleeps on a character falls when the character goes") {
    enum class Way : std::uint8_t { Walk, Teleport, Remove, Crouch };
    for (const Way way : {Way::Walk, Way::Teleport, Way::Remove, Way::Crouch}) {
        CAPTURE(static_cast<int>(way));
        physics::World world = makeWorld();
        add(world, floorBody());
        // Two posts share the load: a character alone would not carry a crate in balance.
        add(world, block(2, {0.0, 0.9, -1.0}, {0.2F, 0.9F, 0.2F}));
        const physics::CharacterId id = add(world, walker(0.0));
        const physics::BodyId crate = add(world, {.shape = {.halfExtents = {0.4F, 0.2F, 0.4F}},
                                                  .pose = {.position = {0.0, 2.03, 0.0}},
                                                  .density = 50.0F,
                                                  .lockedAxes = 0b111000,
                                                  .user = 3});
        run(world, 240, {.id = id}, 0);
        const double resting = world.bodyState(crate).pose.position.y;
        CHECK(resting > 1.9);
        CHECK(world.bodyState(crate).linearVelocity == Vec3{});
        physics::CharacterMove move{.id = id};
        switch (way) {
        case Way::Walk:
            move.velocity = {3.0F, 0.0F, 0.0F};
            break;
        case Way::Teleport:
            world.teleportCharacter(id, {.position = {10.0, 0.0, 0.0}});
            break;
        case Way::Remove:
            world.removeCharacter(id);
            break;
        case Way::Crouch:
            move.halfHeight = 0.1F;
            break;
        }
        run(world, 90, move, 0);
        CHECK(world.bodyState(crate).pose.position.y < resting - 0.5);
    }
}

TEST_CASE("a character walks under a load") {
    for (const float density : {5.0F, 50.0F, 500.0F}) {
        CAPTURE(density);
        physics::World world = makeWorld();
        add(world, floorBody());
        const physics::CharacterId id = add(world, walker(0.0));
        const physics::BodyId crate = add(world, {.shape = {.halfExtents = {0.4F, 0.2F, 0.4F}},
                                                  .pose = {.position = {0.0, 4.0, 0.0}},
                                                  .density = density,
                                                  .lockedAxes = 0b111000,
                                                  .user = 3});
        run(world, 120, {.id = id}, 0);
        CHECK(world.bodyState(crate).pose.position.y == doctest::Approx(2.02).epsilon(0.02));
        CHECK(std::abs(world.characterPose(id).position.y) < 0.01);
        CHECK(std::abs(world.characterPose(id).position.x) < 0.01);
        run(world, 60, {.id = id, .velocity = {2.0F, 0.0F, 0.0F}}, 0);
        CHECK(world.characterPose(id).position.x == doctest::Approx(2.0).epsilon(0.05));
    }
}

TEST_CASE("a character takes a body slot and gives it back") {
    auto created = physics::World::create({.maxBodies = 2}, nullptr);
    REQUIRE(created.has_value());
    physics::World& world = *created;
    const physics::BodyId floor = add(world, floorBody());
    const physics::CharacterId id = add(world, walker(0.0));
    const physics::BodyId body = world.characterBody(id);
    CHECK(body.value == 1);
    CHECK(world.bodyCount() == 2);
    CHECK_FALSE(world.addCharacter(walker(1.0)).has_value());
    CHECK_FALSE(world.addBody(floorBody()).has_value());
    world.removeCharacter(id);
    CHECK(world.bodyCount() == 1);
    CHECK(world.characterCount() == 0);
    const physics::BodyId reused = world.characterBody(add(world, walker(0.0)));
    CHECK(reused.value == body.value);
    CHECK(reused.generation == body.generation + 1);
    world.removeBody(floor);
    CHECK_FALSE(world.addCharacter({.radius = -1.0F}).has_value());
    CHECK(world.bodyCount() == 1);
}

namespace {

/// Characters that walk, jump, crouch and turn among loose crates and spheres, a sensor, a beam
/// and a kinematic sweeper.
class Crowd {
public:
    static constexpr int kTicks = 300;
    static constexpr std::uint32_t kCharacters = 6;

    static void build(physics::World& world) {
        add(world, floorBody());
        physics::BodyDesc sensor = block(2, {0.0, 1.0, 0.0}, {1.5F, 1.0F, 1.5F});
        sensor.role = physics::Role::Sensor;
        add(world, sensor);
        add(world, block(3, {3.0, 1.7, 0.0}, {0.8F, 0.5F, 4.0F}));
        physics::BodyDesc sweeper = block(4, {-5.0, 0.3, 0.0}, {0.3F, 0.3F, 3.0F});
        sweeper.motion = physics::Motion::Kinematic;
        sweeper.reportContacts = true;
        add(world, sweeper);
        for (std::uint32_t i = 0; i < kCharacters; ++i) {
            physics::CharacterDesc desc = walker((1.2 * i) - 3.0, 60 + i);
            desc.reportContacts = i % 2 == 0;
            add(world, desc);
        }
        for (int i = 0; i < 16; ++i) {
            const auto type = i % 2 == 0 ? physics::ShapeType::Box : physics::ShapeType::Sphere;
            add(world,
                {.shape = {.type = type, .halfExtents = {0.25F, 0.25F, 0.25F}, .radius = 0.2F},
                 .pose = {.position = {(i % 4) - 1.5, 2.5 + (0.6 * i), (i % 3) - 1.0}},
                 .density = 60.0F,
                 .user = static_cast<std::uint64_t>(10 + i),
                 .reportContacts = i % 3 == 0});
        }
    }

    static void step(physics::World& world, int tick) {
        world.moveKinematic(physics::BodyId{3}, {.position = {-5.0 + (0.02 * tick), 0.3, 0.0}},
                            kDt);
        if (tick == 120) {
            world.teleportCharacter(physics::CharacterId{4}, {.position = {0.0, 3.0, 0.0}});
        }
        if (tick == 180) {
            world.removeCharacter(physics::CharacterId{1});
        }
        std::vector<physics::CharacterMove> moves;
        for (std::uint32_t i = 0; i < kCharacters; ++i) {
            const int phase = tick + (static_cast<int>(i) * 23);
            const float x = phase % 160 < 80 ? 2.0F : -2.0F;
            const float z = phase % 100 < 50 ? 0.7F : -0.7F;
            moves.push_back({.id = physics::CharacterId{i},
                             .velocity = {x, 0.0F, z},
                             .jumpSpeed = phase % 70 == 0 ? 3.5F : 0.0F,
                             .facing = {x, 0.0F, z},
                             .halfHeight = phase % 90 < 45 ? 0.2F : 0.0F});
        }
        REQUIRE(world.step(kDt, moves).has_value());
    }

    static std::vector<std::vector<std::byte>> states(kagami::JobSystem* jobs) {
        physics::World world = makeWorld(jobs);
        build(world);
        std::vector<std::vector<std::byte>> out;
        for (int tick = 0; tick < kTicks; ++tick) {
            step(world, tick);
            out.push_back(state(world));
        }
        return out;
    }
};

} // namespace

TEST_CASE("P-character: characters do not depend on the workers and survive a rollback") {
    const std::vector<std::vector<std::byte>> reference = Crowd::states(nullptr);
    for (const std::uint32_t workers : {1U, 4U}) {
        CAPTURE(workers);
        auto jobs = kagami::JobSystem::create({.workerCount = workers});
        REQUIRE(jobs.has_value());
        CHECK(Crowd::states(jobs->get()) == reference);
    }
    // At several ticks some characters are crouched, so a rebuilt one starts at another size.
    for (const std::size_t saved : {20U, 77U, 110U, 125U}) {
        CAPTURE(saved);
        physics::World world = makeWorld();
        Crowd::build(world);
        REQUIRE(world.restoreState(reference[saved]).has_value());
        CHECK(state(world) == reference[saved]);
        for (std::size_t tick = saved + 1; tick < reference.size(); ++tick) {
            Crowd::step(world, static_cast<int>(tick));
            REQUIRE(state(world) == reference[tick]);
        }
    }
}
