// SPDX-License-Identifier: Apache-2.0
// Agents and the mesh of a world (docs/gameplay.md §9.1), with the gate P-nav.
#include "cook_output.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/runtime/nav_tiles.hpp>
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

Entity spawn(World& world, const SpawnEntity& command) {
    const auto result = world.apply(command);
    REQUIRE(result.has_value());
    return result.value_or(CommandResult{}).entity;
}

Entity block(World& world, const Vec3d& center, const Vec3& halfExtents) {
    return spawn(world,
                 {.rigidBody = RigidBody{.motion = MotionType::Static, .halfExtents = halfExtents},
                  .transform = {.position = center}});
}

/// A floor of 24 x 24 m at height 0. A wall along Z at x = 0 has a door in the middle, 2 m wide and
/// closed. Beyond it, stairs lead to a platform 1 m high.
struct Course {
    World world;
    Entity door;
    Entity walker;

    void open(bool wide) {
        REQUIRE(world.apply(SetNavBlocker{
            .entity = door,
            .blocker = {.halfExtents = {0.1F, 1.0F, 1.0F}, .active = wide ? 0U : 1U}}));
    }
    void go(const Vec3d& goal) {
        REQUIRE(world.apply(
            SetNavAgent{.entity = walker, .agent = {.goal = goal, .active = 1, .speed = 4.0F}}));
    }
    void run(int ticks) {
        for (int i = 0; i < ticks; ++i) {
            world.tick();
        }
    }
    [[nodiscard]] const NavAgent& agent() const { return *world.registry().get<NavAgent>(walker); }
    [[nodiscard]] Vec3d place() const { return world.registry().get<Transform>(walker)->position; }
    [[nodiscard]] double speed() const {
        const Vec3 v = world.registry().get<CharacterInput>(walker)->velocity;
        return std::hypot(v.x, v.y, v.z);
    }
};

constexpr Vec3d kStart{-6.0, 0.0, 3.0};
constexpr Vec3d kPlatform{8.0, 1.0, 5.0};

Course makeCourse(JobSystem* jobs = nullptr, SimulationLibrary* library = nullptr) {
    auto created = World::create(Registry{}, jobs, library);
    REQUIRE(created.has_value());
    created->setJournaling(true);
    Course course{.world = std::move(*created), .door = {}, .walker = {}};
    World& world = course.world;
    REQUIRE(world.apply(SetNavigation{
        {.boundsMin = {-12.0, -2.0, -12.0}, .boundsMax = {12.0, 6.0, 12.0}, .active = 1}}));
    block(world, {0.0, -0.5, 0.0}, {12.0F, 0.5F, 12.0F});
    block(world, {0.0, 1.0, -6.5}, {0.1F, 1.0F, 5.5F});
    block(world, {0.0, 1.0, 6.5}, {0.1F, 1.0F, 5.5F});
    block(world, {8.6, 0.5, 5.0}, {2.0F, 0.5F, 2.0F});
    for (int i = 0; i < 4; ++i) {
        const float half = 0.125F * static_cast<float>(i + 1);
        block(world, {5.2 + (0.4 * i), half, 5.0}, {0.2F, half, 1.0F});
    }
    course.door = spawn(world, {.navBlocker = NavBlocker{.halfExtents = {0.1F, 1.0F, 1.0F}},
                                .transform = {.position = {0.0, 1.0, 0.0}}});
    course.walker = spawn(world, {.character = Character{.radius = 0.25F, .halfHeight = 0.5F},
                                  .navAgent = NavAgent{},
                                  .transform = {.position = kStart}});
    return course;
}

/// The path between two places that are near the mesh.
navigation::Path walk(const World& world, const Vec3d& from, const Vec3d& to) {
    const auto path = world.findPath(from, to);
    REQUIRE(path.has_value());
    return path.value_or(navigation::Path{});
}

double distance(const Vec3d& a, const Vec3d& b) {
    return std::hypot(a.x - b.x, a.y - b.y, a.z - b.z);
}

/// The tiles of a new world with the same registry.
NavTiles fresh(const World& world) {
    const auto copy = World::create(world.registry());
    REQUIRE(copy.has_value());
    return copy->navTiles();
}

} // namespace

TEST_CASE("P-nav: an agent waits at a closed door, and walks through it and up the stairs") {
    Course course = makeCourse();
    course.run(30); // Not active: nothing moves.
    CHECK(course.agent().status == NavStatus::Idle);
    CHECK(distance(course.place(), kStart) < 0.01);

    course.go(kPlatform);
    course.run(240);
    CHECK(course.agent().status == NavStatus::Blocked);
    CHECK(course.speed() == 0.0);
    CHECK(course.place().x < -0.3);
    CHECK(course.place().x > -1.5);

    course.open(true);
    course.run(20);
    CHECK(course.agent().status == NavStatus::Moving);
    CHECK(course.speed() == doctest::Approx(4.0).epsilon(0.001));
    course.run(280);
    CHECK(course.agent().status == NavStatus::Arrived);
    CHECK(course.speed() == 0.0);
    CHECK(distance(course.place(), kPlatform) < 0.3);

    // Follows a goal, and stops once when it is switched off.
    course.go({8.0, 1.0, 4.0});
    course.run(8);
    CHECK(course.agent().status == NavStatus::Moving);
    CHECK(course.speed() > 0.0);
    REQUIRE(course.world.apply(SetNavAgent{.entity = course.walker, .agent = {}}));
    course.run(1);
    CHECK(course.agent().status == NavStatus::Idle);
    CHECK(course.speed() == 0.0);
}

TEST_CASE("An agent arrives where its goal is by then, as near as it shall") {
    Course course = makeCourse();
    NavAgent agent{.goal = {-6.0, 0.0, 0.0}, .active = 1, .speed = 4.0F, .stopDistance = 0.02F};
    // Fewer steps than between two paths, each too short for a new one.
    REQUIRE(course.world.apply(SetNavAgent{.entity = course.walker, .agent = agent}));
    course.run(40);
    Registry drifted = course.world.registry();
    agent = course.agent();
    REQUIRE(agent.status == NavStatus::Moving);
    agent.goal = {-6.0, 0.0, -0.3};
    agent.replan = 19;
    drifted.set(course.walker, agent);
    auto world = World::create(std::move(drifted));
    REQUIRE(world.has_value());
    course.world = std::move(*world);
    while (course.agent().status == NavStatus::Moving) {
        course.run(1);
    }
    CHECK(course.agent().status == NavStatus::Arrived);
    CHECK(distance(course.place(), {-6.0, 0.0, -0.3}) <= 0.021);
}

TEST_CASE("An agent off the mesh, without one or without a way stays where it is") {
    Course course = makeCourse();
    course.go({100.0, 0.0, 0.0});
    course.run(5);
    CHECK(course.agent().status == NavStatus::Blocked);
    CHECK(course.speed() == 0.0);
    // Above the ground it is reached as far as it can be.
    course.go({-6.0, 1.2, 0.0});
    course.run(120);
    CHECK(course.agent().status == NavStatus::Arrived);
    course.go({-6.0, 0.0, 5.0});
    REQUIRE(course.world.apply(SetNavigation{}));
    course.run(5);
    CHECK(course.agent().status == NavStatus::Blocked);
    CHECK_FALSE(course.world.findPath(kStart, kStart));
}

TEST_CASE("P-nav: the mesh of an edited world is that of a new one") {
    Course course = makeCourse();
    World& world = course.world;
    const auto reaches = [&world] { return walk(world, kStart, {6.0, 0.0, 0.0}).reached; };
    const NavTiles before = world.navTiles();
    CHECK(before.size() == 9);
    CHECK_FALSE(reaches());

    // Without a tick, and back by a rollback.
    REQUIRE(world.begin());
    course.open(true);
    CHECK(reaches());
    const Entity crate = block(world, {-3.0, 0.5, 3.0}, {0.5F, 0.5F, 0.5F});
    CHECK(world.navTiles() == fresh(world));
    CHECK(world.navTiles() != before);
    REQUIRE(world.apply(SetTransform{.entity = crate, .transform = {.position = {0.0, 0.5, 0.0}}}));
    CHECK(world.navTiles() == fresh(world));
    REQUIRE(world.apply(RemoveEntity{.entity = crate}));
    CHECK(reaches());
    REQUIRE(world.rollback());
    CHECK(world.navTiles() == before);
    CHECK_FALSE(reaches());

    // Bodies that move, sensors and other groups are no part of it.
    spawn(world, {.rigidBody = RigidBody{}, .transform = {.position = {-6.0, 0.5, -3.0}}});
    RigidBody zone{.motion = MotionType::Static, .halfExtents = {2.0F, 2.0F, 2.0F}};
    zone.role = BodyRole::Sensor;
    spawn(world, {.rigidBody = zone, .transform = {.position = {-6.0, 0.5, -3.0}}});
    CHECK(world.navTiles() == before);
    Navigation other = world.registry().resource<Navigation>();
    other.collidesWith = 2;
    REQUIRE(world.apply(SetNavigation{other}));
    CHECK(world.navTiles().empty());
}

TEST_CASE("P-nav: replays agree for any number of workers, from the start and from the middle") {
    Course course = makeCourse();
    const Snapshot start = course.world.snapshot();
    std::vector<std::uint64_t> hashes;
    std::optional<Snapshot> middle;
    const auto run = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) {
            course.world.tick();
            hashes.push_back(course.world.stateHash());
        }
    };
    course.go(kPlatform);
    run(100);
    course.open(true);
    block(course.world, {-3.0, 0.5, 2.0}, {0.5F, 0.5F, 0.5F});
    run(37);
    middle = course.world.snapshot();
    run(60);
    REQUIRE(course.world.apply(
        SetTransform{.entity = course.walker, .transform = {.position = {-6.0, 0.0, -6.0}}}));
    run(80);
    CHECK(course.agent().status == NavStatus::Moving);

    for (const std::uint32_t workers : {0U, 1U, 4U}) {
        std::unique_ptr<JobSystem> jobs;
        if (workers != 0) {
            auto created = JobSystem::create({.workerCount = workers});
            REQUIRE(created.has_value());
            jobs = std::move(*created);
        }
        const auto all = World::replay(start, course.world.journal(), hashes.size(), jobs.get());
        REQUIRE(all.has_value());
        CHECK(*all == hashes);
        const auto rest =
            World::replay(*middle, course.world.journal(), hashes.size() - 137, jobs.get());
        REQUIRE(rest.has_value());
        CHECK(*rest == std::vector(hashes.begin() + 137, hashes.end()));
    }

    // The commands and components survive the session file.
    const auto bytes =
        writeSession({.start = start, .journal = course.world.journal(), .hashes = hashes});
    const auto session = readSession(bytes);
    REQUIRE(session.has_value());
    const auto again = World::replay(session->start, session->journal, session->hashes.size());
    REQUIRE(again.has_value());
    CHECK(*again == hashes);
}

TEST_CASE("Scripts ask for paths and drive agents") {
    Course course = makeCourse();
    course.open(true);
    constexpr auto kSource = R"(
        function tick(self)
            local values = {0, 0, 0, 0, 0, 0, 0, 0}
            local points, reached = kagami.find_path({-6, 0, 3}, {6, 0, 3})
            values[1] = #points
            values[2] = reached and 1 or 0
            values[3] = points[#points][1]
            values[4] = kagami.find_path({-6, 0, 3}, {60, 0, 3}) == nil and 1 or 0
            kagami.set(self, "ScriptState", {values = values})
            kagami.set(self, "NavAgent", {active = 1, goal = {-6, 0, -3}})
        end
    )";
    REQUIRE(course.world.apply(SetScript{.name = "guide", .source = kSource}));
    REQUIRE(course.world.apply(SetScript{.name = "greedy", .source = R"(
        function tick(self)
            for i = 1, 21 do kagami.find_path({-6, 0, 3}, {6, 0, 3}) end
        end
    )"}));
    Script guide;
    std::ranges::copy(std::string_view("guide"), guide.name.begin());
    Script greedy;
    std::ranges::copy(std::string_view("greedy"), greedy.name.begin());
    const Entity walker = spawn(course.world, {.character = Character{},
                                               .script = guide,
                                               .scriptState = ScriptState{},
                                               .navAgent = NavAgent{},
                                               .transform = {.position = {-6.0, 0.0, 6.0}}});
    course.run(1);
    CHECK(course.world.scriptErrors().empty());
    const auto& values = course.world.registry().get<ScriptState>(walker)->values;
    CHECK(values[0] >= 2.0);
    CHECK(values[1] == 1.0);
    CHECK(values[2] == doctest::Approx(6.0));
    CHECK(values[3] == 1.0);
    // The agent moves in the same tick.
    CHECK(course.world.registry().get<NavAgent>(walker)->status == NavStatus::Moving);
    CHECK(course.world.registry().get<Transform>(walker)->position.z < 5.99);

    spawn(course.world, {.script = greedy});
    course.run(1);
    CHECK(course.world.scriptErrors().size() == 1);
}

TEST_CASE("P-nav: cooked tiles are those that a world builds, and only a cache") {
    const NavTiles tiles = makeCourse().world.navTiles();
    const std::vector<std::byte> file = writeNavTiles(tiles);
    const auto read = readNavTiles(file);
    REQUIRE(read.has_value());
    CHECK(*read == tiles);
    for (const std::size_t at :
         {std::size_t{0}, std::size_t{4}, file.size() / 2, file.size() - 1}) {
        std::vector<std::byte> damaged = file;
        damaged[at] ^= std::byte{1};
        CHECK_FALSE(readNavTiles(damaged));
    }
    CHECK_FALSE(readNavTiles(std::span(file).first(file.size() - 1)));
    CHECK_FALSE(readNavTiles({}));

    // Tiles without ground under the same keys show that a world takes what is there.
    const test::ScratchDir directory("nav-tiles");
    test::CookOutput(directory.path()).finish();
    const auto write = [&directory](std::span<const std::byte> bytes) {
        REQUIRE(platform::writeFileAtomic(directory.path() / kNavTilesFile, bytes));
    };
    NavTiles empty = tiles;
    for (auto& [key, data] : empty) {
        data.clear();
    }
    write(writeNavTiles(empty));
    const auto wrong = test::CookOutput(directory.path()).open();
    CHECK_FALSE(makeCourse(nullptr, wrong.get()).world.findPath(kStart, kStart));
    write(file);
    const auto library = test::CookOutput(directory.path()).open();
    const Course course = makeCourse(nullptr, library.get());
    CHECK(course.world.navTiles() == tiles);
    CHECK(course.world.findPath(kStart, {-6.0, 0.0, 0.0}));
    write(std::span(file).first(100)); // Damaged: the world builds its own.
    const auto without = test::CookOutput(directory.path()).open();
    CHECK(makeCourse(nullptr, without.get()).world.navTiles() == tiles);
}

TEST_CASE("Navigation components from outside are checked, and move with their scene") {
    Course course = makeCourse();
    World& world = course.world;
    constexpr float kNan = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(world.apply(SetNavigation{{.boundsMax = {4000.0, 24.0, 32.0}}}));
    CHECK_FALSE(world.apply(SetNavigation{{.cellSize = 0.0F}}));
    CHECK_FALSE(world.apply(SetNavigation{{.collidesWith = 0x8000U}}));
    CHECK_FALSE(world.apply(SetNavBlocker{.entity = course.door, .blocker = {.active = 2}}));
    CHECK_FALSE(world.apply(
        SetNavBlocker{.entity = course.door, .blocker = {.halfExtents = {0.0F, 1.0F, 1.0F}}}));
    CHECK_FALSE(world.apply(SetNavAgent{.entity = course.walker, .agent = {.speed = kNan}}));
    CHECK_FALSE(world.apply(SetNavAgent{.entity = course.walker, .agent = {.goal = {2e9, 0, 0}}}));
    CHECK_FALSE(world.apply(SpawnEntity{.navAgent = NavAgent{.stopDistance = -1.0F}}));
    CHECK_FALSE(
        parseSceneJson(R"({"schema_version": 26, "resources": {"Navigation":
        {"cellSize": -1}}, "entities": []})")
            .and_then([](Registry registry) { return World::create(std::move(registry)); }));

    // Far from the origin the paths are the same.
    course.open(true);
    const navigation::Path here = walk(world, kStart, {6.0, 0.0, 0.0});
    const Vec3d offset{100'000.0, 0.0, -100'000.0};
    Registry moved = world.registry();
    translateScene(moved, offset);
    CHECK(moved.get<NavAgent>(course.walker)->goal == offset);
    const auto far = World::create(std::move(moved));
    REQUIRE(far.has_value());
    const navigation::Path there = walk(*far, kStart + offset, Vec3d{6.0, 0.0, 0.0} + offset);
    REQUIRE(there.points.size() == here.points.size());
    for (std::size_t i = 0; i < here.points.size(); ++i) {
        CHECK(distance(there.points[i], here.points[i] + offset) < 0.02);
    }
}

} // namespace kagami::runtime
