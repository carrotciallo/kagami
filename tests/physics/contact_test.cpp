// SPDX-License-Identifier: Apache-2.0
// Contact events (docs/physics.md §4, gate P-events of §9).
#include <kagami/core/binary_io.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/physics/collider.hpp>
#include <kagami/physics/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <numbers>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace physics = kagami::physics;
using kagami::Guid;
using kagami::Vec3;
using physics::ContactEvent;
using physics::ContactPhase;

namespace {

constexpr float kDt = 1.0F / 60.0F;
constexpr Guid kStone{.high = 1, .low = 1};
constexpr Guid kWood{.high = 1, .low = 2};

physics::World makeWorld(kagami::JobSystem* jobs = nullptr) {
    auto world = physics::World::create({}, jobs);
    REQUIRE(world.has_value());
    return std::move(*world);
}

physics::BodyId add(physics::World& world, const physics::BodyDesc& desc, physics::BodyId id = {}) {
    const auto added = world.addBody(desc, id);
    REQUIRE(added.has_value());
    return added.value_or(physics::BodyId{});
}

physics::BodyDesc floorBody(std::uint64_t user) {
    return {.shape = {.halfExtents = {20.0F, 0.5F, 20.0F}},
            .motion = physics::Motion::Static,
            .pose = {.position = {0.0, -0.5, 0.0}},
            .surface = {.material = kStone},
            .user = user};
}

/// A 1000 kg cube of 1 m whose bottom is `height` above the ground.
physics::BodyDesc crate(std::uint64_t user, double height) {
    return {.pose = {.position = {0.0, height + 0.5, 0.0}},
            .surface = {.material = kWood},
            .user = user,
            .reportContacts = true};
}

/// The only event of the last step, which must be about `a` and `b`.
ContactEvent only(const physics::World& world, std::uint64_t a, std::uint64_t b) {
    REQUIRE(world.contacts().size() == 1);
    const ContactEvent event = world.contacts().front();
    CHECK(event.a == a);
    CHECK(event.b == b);
    return event;
}

/// Counts the events of a phase over `ticks` steps.
struct Count {
    int enter = 0;
    int stay = 0;
    int exit = 0;
};
Count run(physics::World& world, int ticks) {
    Count count;
    for (int tick = 0; tick < ticks; ++tick) {
        REQUIRE(world.step(kDt, {}).has_value());
        for (const ContactEvent& event : world.contacts()) {
            count.enter += event.phase == ContactPhase::Enter ? 1 : 0;
            count.stay += event.phase == ContactPhase::Stay ? 1 : 0;
            count.exit += event.phase == ContactPhase::Exit ? 1 : 0;
        }
    }
    return count;
}

std::vector<std::byte> state(const physics::World& world) {
    kagami::BinaryWriter out;
    world.saveState(out);
    return out.take();
}

/// Gate scene: a mesh floor, a sensor, a kinematic sweeper, and compounds, spheres and boxes, one
/// of them swept, with a teleport, a removal and a replacement on the way.
class Yard {
public:
    static constexpr int kTicks = 420;

    Yard()
        : floor_(meshFloor()), dumbbell_(dumbbell()),
          bodies_{{.shape = {.type = physics::ShapeType::Collider, .collider = &floor_},
                   .motion = physics::Motion::Static,
                   .user = 100},
                  {.shape = {.halfExtents = {3.0F, 0.5F, 3.0F}},
                   .motion = physics::Motion::Static,
                   .pose = {.position = {0.0, 0.5, 0.0}},
                   .role = physics::Role::Sensor,
                   .user = 101},
                  {.shape = {.halfExtents = {0.3F, 0.3F, 4.0F}},
                   .motion = physics::Motion::Kinematic,
                   .pose = {.position = {-6.0, 0.3, 0.0}},
                   .user = 102,
                   .reportContacts = true}} {
        for (int layer = 0; layer < 9; ++layer) {
            for (int column = 0; column < 4; ++column) {
                bodies_.push_back(loose(layer, column));
            }
        }
    }

    void build(physics::World& world) const {
        for (const physics::BodyDesc& body : bodies_) {
            add(world, body);
        }
    }

    void step(physics::World& world, int tick) const {
        world.moveKinematic(physics::BodyId{2},
                            {.position = {-6.0 + (0.03 * std::min(tick, 300)), 0.3, 0.0}}, kDt);
        if (tick == 150) {
            world.teleport(physics::BodyId{5}, {.position = {0.0, 6.0, 0.0}});
        }
        if (tick == 200) {
            world.removeBody(physics::BodyId{9});
        }
        if (tick == 230) {
            physics::BodyDesc smaller = bodies_[12];
            smaller.shape = {.type = physics::ShapeType::Sphere, .radius = 0.2F};
            smaller.pose = world.bodyState(physics::BodyId{12}).pose;
            world.removeBody(physics::BodyId{12});
            add(world, smaller);
        }
        REQUIRE(world.step(kDt, {}).has_value());
    }

    /// The saved state, with the events, after each tick.
    [[nodiscard]] std::vector<std::vector<std::byte>> states(kagami::JobSystem* jobs) const {
        physics::World world = makeWorld(jobs);
        build(world);
        std::vector<std::vector<std::byte>> out;
        for (int tick = 0; tick < kTicks; ++tick) {
            step(world, tick);
            out.push_back(state(world));
        }
        return out;
    }

private:
    static physics::Collider load(const kagami::Result<physics::CookedCollider>& cooked) {
        REQUIRE(cooked.has_value());
        constexpr std::array<std::optional<physics::Surface>, 1> kNone{};
        auto collider = physics::Collider::load(cooked->stream, kNone);
        REQUIRE(collider.has_value());
        return std::move(*collider);
    }

    /// 16 x 16 m in cells of 1 m.
    static physics::Collider meshFloor() {
        std::vector<Vec3> vertices;
        std::vector<std::uint32_t> indices;
        for (int z = -8; z < 8; ++z) {
            for (int x = -8; x < 8; ++x) {
                for (const auto& [dx, dz] : std::array<std::pair<int, int>, 6>{
                         {{0, 0}, {0, 1}, {1, 1}, {0, 0}, {1, 1}, {1, 0}}}) {
                    indices.push_back(static_cast<std::uint32_t>(vertices.size()));
                    vertices.push_back(
                        {static_cast<float>(x + dx), 0.0F, static_cast<float>(z + dz)});
                }
            }
        }
        const std::vector<std::uint32_t> slots(indices.size() / 3, 0);
        return load(physics::cookMeshCollider(vertices, indices, slots, 1));
    }

    /// Two cubes with a gap between them.
    static physics::Collider dumbbell() {
        std::array<physics::HullSource, 2> cubes;
        for (std::uint32_t i = 0; i < 16; ++i) {
            const float center = i < 8 ? -0.6F : 0.6F;
            cubes.at(i / 8).points.push_back({center + ((i & 1U) != 0 ? 0.3F : -0.3F),
                                              (i & 2U) != 0 ? 0.3F : -0.3F,
                                              (i & 4U) != 0 ? 0.3F : -0.3F});
        }
        return load(physics::cookHullCollider(cubes, 1));
    }

    [[nodiscard]] physics::BodyDesc loose(int layer, int column) const {
        const int i = (layer * 4) + column;
        physics::ShapeDesc shape{.type = physics::ShapeType::Box,
                                 .halfExtents = {0.3F, 0.4F, 0.3F}};
        if (i % 3 == 0) {
            shape = {.type = physics::ShapeType::Collider, .collider = &dumbbell_};
        } else if (i % 3 == 1) {
            shape = {.type = physics::ShapeType::Sphere, .radius = 0.35F};
        }
        const bool swept = i == 7;
        return {.shape = shape,
                .pose = {.position = {(1.1 * column) - 1.6, 1.0 + (0.8 * layer),
                                      (0.9 * (i % 3)) - 0.9}},
                .linearVelocity = {0.0F, 0.0F, swept ? 40.0F : 0.0F},
                .sweep = swept ? physics::Sweep::Linear : physics::Sweep::Discrete,
                // Descending: the order of events differs from the order of ids.
                .user = static_cast<std::uint64_t>(90 - i),
                .reportContacts = true};
    }

    physics::Collider floor_;
    physics::Collider dumbbell_;
    std::vector<physics::BodyDesc> bodies_; ///< Point to the colliders: a Yard stays in place.
};

} // namespace

TEST_CASE("a landing crate enters once, stays while it sleeps, and exits once") {
    // The user values decide which body is `a`, whatever the body ids.
    for (const auto& [ground, box] :
         std::array<std::pair<std::uint64_t, std::uint64_t>, 2>{{{7, 9}, {9, 7}}}) {
        CAPTURE(ground);
        physics::World world = makeWorld();
        const physics::BodyId floor = add(world, floorBody(ground));
        const physics::BodyId body = add(world, crate(box, 1.0));
        float speed = 0.0F;
        while (world.contacts().empty()) {
            speed = -world.bodyState(body).linearVelocity.y;
            REQUIRE(world.step(kDt, {}).has_value());
        }
        const ContactEvent hit = only(world, 7, 9);
        CHECK(hit.phase == ContactPhase::Enter);
        CHECK_FALSE(hit.sensor);
        CHECK(hit.point.y == doctest::Approx(0.0).epsilon(0.05));
        CHECK(std::abs(hit.point.x) < 1e-3);
        const bool floorFirst = ground < box;
        CHECK(hit.normal.y == doctest::Approx(floorFirst ? 1.0F : -1.0F));
        CHECK(hit.materialA == (floorFirst ? kStone : kWood));
        CHECK(hit.materialB == (floorFirst ? kWood : kStone));
        CHECK(hit.bodyA == (floorFirst ? floor : body));
        // It stops: its momentum, with the gravity of this step.
        CHECK(speed > 4.0F);
        CHECK(hit.impulse == doctest::Approx(1000.0F * speed).epsilon(0.05));

        const Count rest = run(world, 300);
        CHECK(rest.enter == 0);
        CHECK(rest.stay == 300);
        CHECK(rest.exit == 0);
        CHECK(only(world, 7, 9).impulse == 0.0F);

        world.removeBody(floor);
        CHECK(world.contacts().size() == 1); // Still the last step's.
        REQUIRE(world.step(kDt, {}).has_value());
        CHECK(only(world, 7, 9).phase == ContactPhase::Exit);
        CHECK(run(world, 30).exit == 0);
        CHECK(world.bodyState(body).pose.position.y < 0.0);
    }
}

TEST_CASE("only sensors and bodies that ask for it report contacts") {
    physics::World world = makeWorld();
    add(world, floorBody(1));
    physics::BodyDesc quiet = crate(2, 0.1);
    quiet.reportContacts = false;
    add(world, quiet);
    const Count count = run(world, 60);
    CHECK(count.enter + count.stay + count.exit == 0);
}

TEST_CASE("a sensor reports what passes through it and what sleeps in it") {
    for (const physics::Motion motion : {physics::Motion::Static, physics::Motion::Kinematic}) {
        CAPTURE(static_cast<int>(motion));
        physics::World world = makeWorld();
        add(world, floorBody(1));
        const physics::BodyDesc plate{.shape = {.halfExtents = {2.0F, 0.2F, 2.0F}},
                                      .motion = motion,
                                      .pose = {.position = {0.0, 0.2, 0.0}},
                                      .role = physics::Role::Sensor,
                                      .user = 2};
        const physics::BodyId sensor = add(world, plate);
        physics::BodyDesc box = crate(3, 1.0);
        box.reportContacts = false;
        const physics::BodyId body = add(world, box);
        const Count landing = run(world, 300);
        CHECK(landing.enter == 1);
        CHECK(landing.exit == 0);
        const ContactEvent resting = only(world, 2, 3);
        CHECK(resting.sensor);
        CHECK(resting.phase == ContactPhase::Stay);

        world.teleport(body, {.position = {10.0, 0.5, 0.0}});
        REQUIRE(world.step(kDt, {}).has_value());
        CHECK(only(world, 2, 3).phase == ContactPhase::Exit);
        world.teleport(body, box.pose);
        CHECK(run(world, 300).enter == 1);
        // The sensor leaves a sleeping crate behind.
        world.teleport(sensor, {.position = {0.0, 0.2, 10.0}});
        const Count left = run(world, 60);
        CHECK(left.exit == 1);
        CHECK(left.enter + left.stay == 0);
    }
}

TEST_CASE("a replaced body keeps its pairs through its user value") {
    physics::World world = makeWorld();
    add(world, floorBody(1));
    const physics::BodyId body = add(world, crate(2, 0.0));
    run(world, 200);
    const physics::BodyState at = world.bodyState(body);
    world.removeBody(body);
    physics::BodyDesc wider = crate(2, 0.0);
    wider.shape.halfExtents.x = 1.0F;
    wider.pose = at.pose;
    const physics::BodyId replaced = add(world, wider);
    REQUIRE(world.step(kDt, {}).has_value());
    const ContactEvent event = only(world, 1, 2);
    CHECK(event.phase == ContactPhase::Stay);
    CHECK(event.bodyB == replaced);
}

TEST_CASE("the material of an event is that of the touched triangle") {
    // Two squares side by side: slot 0 for x < 0, slot 1 for x > 0.
    constexpr std::array<Vec3, 6> kVertices{{{-5.0F, 0.0F, -5.0F},
                                             {-5.0F, 0.0F, 5.0F},
                                             {0.0F, 0.0F, 5.0F},
                                             {0.0F, 0.0F, -5.0F},
                                             {5.0F, 0.0F, 5.0F},
                                             {5.0F, 0.0F, -5.0F}}};
    constexpr std::array<std::uint32_t, 12> kIndices{0, 1, 2, 0, 2, 3, 3, 2, 4, 3, 4, 5};
    constexpr std::array<std::uint32_t, 4> kSlots{0, 0, 1, 1};
    const auto cooked = physics::cookMeshCollider(kVertices, kIndices, kSlots, 2);
    REQUIRE(cooked.has_value());
    const std::array<std::optional<physics::Surface>, 2> slots{physics::Surface{.material = kStone},
                                                               std::nullopt};
    const auto mesh = physics::Collider::load(cooked->stream, slots);
    REQUIRE(mesh.has_value());
    physics::World world = makeWorld();
    add(world, {.shape = {.type = physics::ShapeType::Collider, .collider = &*mesh},
                .motion = physics::Motion::Static,
                .surface = {.material = kWood}, // Of the slot without a surface.
                .user = 1});
    for (const std::uint64_t user : {2U, 3U}) {
        REQUIRE(world.step(kDt, {}).has_value());
        const physics::BodyDesc ball{.shape = {.type = physics::ShapeType::Sphere, .radius = 0.25F},
                                     .pose = {.position = {user == 2 ? -2.0 : 2.0, 0.3, 0.0}},
                                     .user = user,
                                     .reportContacts = true};
        add(world, ball);
    }
    run(world, 60);
    REQUIRE(world.contacts().size() == 2);
    CHECK(world.contacts()[0].materialA == kStone);
    CHECK(world.contacts()[1].materialA == kWood);
    CHECK(world.contacts()[0].materialB == Guid{});
}

TEST_CASE("P-events: events do not depend on the workers and survive a rollback") {
    const Yard yard;
    const std::vector<std::vector<std::byte>> reference = yard.states(nullptr);
    for (const std::uint32_t workers : {1U, 4U}) {
        CAPTURE(workers);
        auto jobs = kagami::JobSystem::create({.workerCount = workers});
        REQUIRE(jobs.has_value());
        CHECK(yard.states(jobs->get()) == reference);
    }

    // Rebuilt from a state in the middle of the run, the events (part of the state) continue.
    constexpr std::size_t kSaved = 140;
    physics::World world = makeWorld();
    yard.build(world);
    REQUIRE(world.restoreState(reference[kSaved]).has_value());
    CHECK(state(world) == reference[kSaved]);
    for (std::size_t tick = kSaved + 1; tick < reference.size(); ++tick) {
        yard.step(world, static_cast<int>(tick));
        REQUIRE(state(world) == reference[tick]);
    }
}

TEST_CASE("the events of each pair alternate between Enter and Exit") {
    const Yard yard;
    physics::World world = makeWorld();
    yard.build(world);
    std::map<std::pair<std::uint64_t, std::uint64_t>, bool> touching;
    int enters = 0;
    int exits = 0;
    for (int tick = 0; tick < Yard::kTicks; ++tick) {
        yard.step(world, tick);
        const std::span<const ContactEvent> events = world.contacts();
        CHECK(std::ranges::is_sorted(
            events, {}, [](const ContactEvent& event) { return std::pair(event.a, event.b); }));
        for (const ContactEvent& event : events) {
            bool& touched = touching[{event.a, event.b}];
            CHECK(touched == (event.phase != ContactPhase::Enter));
            touched = event.phase != ContactPhase::Exit;
            enters += event.phase == ContactPhase::Enter ? 1 : 0;
            exits += event.phase == ContactPhase::Exit ? 1 : 0;
        }
        // Every touching pair has an event.
        CHECK(static_cast<std::ptrdiff_t>(events.size()) >=
              std::ranges::count(touching, true, [](const auto& pair) { return pair.second; }));
    }
    CHECK(enters > 60);
    CHECK(exits > 30);
}

TEST_CASE("the impact of a swept ball counts once, at its speed") {
    physics::World world = makeWorld();
    add(world, {.shape = {.halfExtents = {0.025F, 2.0F, 2.0F}},
                .motion = physics::Motion::Static,
                .user = 1});
    constexpr float kRadius = 0.1F;
    constexpr float kSpeed = 50.0F;
    add(world, {.shape = {.type = physics::ShapeType::Sphere, .radius = kRadius},
                .pose = {.position = {-2.0, 0.0, 0.0}},
                .linearVelocity = {kSpeed, 0.0F, 0.0F},
                .sweep = physics::Sweep::Linear,
                .user = 2,
                .reportContacts = true});
    float impulse = 0.0F;
    int enters = 0;
    for (int tick = 0; tick < 10; ++tick) {
        REQUIRE(world.step(kDt, {}).has_value());
        for (const ContactEvent& event : world.contacts()) {
            impulse += event.impulse;
            enters += event.phase == ContactPhase::Enter ? 1 : 0;
        }
    }
    const float mass =
        1000.0F * 4.0F / 3.0F * std::numbers::pi_v<float> * kRadius * kRadius * kRadius;
    CHECK(enters == 1);
    CHECK(impulse == doctest::Approx(mass * kSpeed).epsilon(0.05));
}

TEST_CASE("a crate at rest a hair above its support falls when the support goes") {
    physics::World world = makeWorld();
    const physics::BodyId floor = add(world, floorBody(1));
    const physics::BodyId body = add(world, crate(2, 0.0));
    run(world, 300);
    CHECK(world.bodyState(body).pose.position.y > 0.5);
    world.removeBody(floor);
    run(world, 30);
    CHECK(world.bodyState(body).pose.position.y < 0.0);
}
