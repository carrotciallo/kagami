// SPDX-License-Identifier: Apache-2.0
// Gameplay framework (docs/gameplay.md §2 to §4): script assets, events, timers, prefabs, removal
// and teleports, with the gates P-state, P-events and P-spawn.
#include "cook_output.hpp"
#include "scratch_dir.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <memory>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

constexpr Guid kDoor{.high = 5, .low = 1}; ///< A frame, a leaf on a hinge to the world and a lamp.
constexpr Guid kSun{.high = 5, .low = 2};  ///< A Sun light.
constexpr Guid kBroken{.high = 5, .low = 3}; ///< Its script is missing.
constexpr Guid kCount{.high = 6, .low = 1}; ///< Adds the value of every message to its first value.

/// The library of a cook output with the assets above.
std::unique_ptr<SimulationLibrary> openLibrary(const std::filesystem::path& directory) {
    test::CookOutput output(directory);
    const auto scene = [&](const Guid& guid, const std::string& entities) {
        const auto registry = parseSceneJson(
            std::format(R"({{"schema_version": {}, "entities": [{}]}})", kSchemaVersion, entities));
        INFO((registry ? std::string{} : registry.error().message));
        REQUIRE(registry.has_value());
        output.add(guid, cooked::AssetType::Scene, writeCookedScene(*registry));
    };
    scene(kDoor, std::format(R"({{"id": 1, "components": {{"Name": {{"value": "frame"}},
            "Transform": {{"position": [0, 1, 0]}}, "Script": {{"name": "{}"}},
            "ScriptState": {{"values": [7, 0, 0, 0, 0, 0, 0, 0]}}}}}},
        {{"id": 2, "components": {{"Name": {{"value": "leaf"}},
            "Transform": {{"position": [2, 1, 0]}},
            "RigidBody": {{"motion": "Dynamic", "halfExtents": [0.5, 1, 0.05], "gravityFactor": 0}}}}}},
        {{"id": 3, "components": {{"Joint": {{"a": 2, "b": 0, "kind": "Hinge",
            "anchorA": [-0.5, 0, 0], "anchorB": [1.5, 1, 0], "axisA": [0, 1, 0],
            "normalA": [1, 0, 0], "axisB": [0, 1, 0], "normalB": [1, 0, 0]}}}}}})",
                             toString(kCount)));
    scene(kSun, R"({"id": 1, "components": {"Transform": {}, "Light": {"kind": "Sun"}}})");
    scene(kBroken, std::format(R"({{"id": 1, "components": {{"Script": {{"name": "{}"}}}}}})",
                               toString(Guid{.high = 6, .low = 9})));
    constexpr std::string_view kSource = R"(
function event(self, event)
    if event.kind ~= "message" then return end
    local values = kagami.get(self, "ScriptState").values
    values[1] += event.value
    values[2] = kagami.tick()
    values[3] = event.from or 0
    kagami.set(self, "ScriptState", { values = values })
end
)";
    output.add(kCount, cooked::AssetType::Script, std::as_bytes(std::span(kSource)));
    output.finish();
    return output.open();
}

struct Fixture {
    test::ScratchDir directory{"framework"};
    std::unique_ptr<SimulationLibrary> library = openLibrary(directory.path());
    World world = [this] {
        auto created = World::create(Registry{}, nullptr, library.get());
        REQUIRE(created.has_value());
        created->setJournaling(true);
        return std::move(*created);
    }();

    /// An entity that runs `source` every tick.
    Entity script(const std::string& name, std::string source) {
        const auto loaded = world.apply(SetScript{.name = name, .source = std::move(source)});
        INFO((loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        Script component;
        std::memcpy(component.name.data(), name.data(), name.size());
        const auto spawned = world.apply(
            SpawnEntity{.name = name, .script = component, .scriptState = ScriptState{}});
        REQUIRE(spawned.has_value());
        return spawned.value_or(CommandResult{}).entity;
    }

    [[nodiscard]] double value(Entity entity, std::size_t index) const {
        const auto* state = world.registry().get<ScriptState>(entity);
        REQUIRE(state != nullptr);
        return state->values.at(index);
    }

    [[nodiscard]] Entity find(std::string_view name) const {
        for (const Entity entity : world.registry().entities()) {
            if (nameOf(world.registry(), entity) == name) {
                return entity;
            }
        }
        return {};
    }

    [[nodiscard]] std::string lastError() const {
        return world.scriptErrors().empty() ? "" : world.scriptErrors().back().message;
    }
};

Transform transformOf(const World& world, Entity entity) {
    const auto* transform = world.registry().get<Transform>(entity);
    REQUIRE(transform != nullptr);
    return *transform;
}

TEST_CASE_FIXTURE(Fixture, "P-spawn: a prefab is placed and turned as a whole") {
    // A quarter turn about +Y takes +X to -Z.
    const auto spawned =
        world.apply(SpawnPrefab{.prefab = kDoor,
                                .position = {10.0, 0.0, 5.0},
                                .rotation = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 1.57079633F),
                                .name = "entrance"});
    INFO((spawned ? std::string{} : spawned.error().message));
    REQUIRE(spawned.has_value());
    const Entity frame = spawned.value_or(CommandResult{}).entity;
    CHECK(nameOf(world.registry(), frame) == "entrance");
    CHECK(value(frame, 0) == 7.0);
    const Entity leaf = find("leaf");
    const Vec3d at = transformOf(world, leaf).position;
    CHECK(at.x == doctest::Approx(10.0));
    CHECK(at.y == 1.0);
    CHECK(at.z == doctest::Approx(3.0));
    CHECK(world.scripts().size() == 1); // Loaded with the prefab.

    // The hinge moved along: the leaf stays on it when pushed.
    const Entity pusher = script("push", std::format(R"(
function tick(self)
    if kagami.tick() == 0 then kagami.impulse({}, {{40, 0, 0}}) end
end)",
                                                     leaf.packed()));
    static_cast<void>(pusher);
    for (int i = 0; i < 60; ++i) {
        world.tick();
    }
    CHECK(lastError().empty());
    const Transform turned = transformOf(world, leaf);
    const Vec3 toHinge = rotate(turned.rotation, {-0.5F, 0.0F, 0.0F});
    CHECK(turned.position.x + toHinge.x == doctest::Approx(10.0).epsilon(1e-3));
    CHECK(turned.position.z + toHinge.z == doctest::Approx(3.5).epsilon(1e-3));
    CHECK(std::abs(turned.position.x - 10.0) > 0.05);
}

TEST_CASE_FIXTURE(Fixture, "P-spawn: scripts learn the id at the call, also with reused slots") {
    const Entity spawner = script("spawner", std::format(R"(
function tick(self)
    local s = kagami.get(self, "ScriptState").values
    if s[1] ~= 0 then
        kagami.remove(s[1])
        kagami.remove(s[3])
    end
    s[2] = s[1]
    s[1] = kagami.spawn("{0}", {{ position = {{kagami.tick(), 0, 0}}, state = {{100}} }})
    s[3] = kagami.spawn("{0}", {{ name = "second" }})
    if kagami.get(s[1], "Transform") ~= nil then error("visible too early") end
    kagami.send(s[1], "hello", {{ value = 5 }})
    if pcall(kagami.remove, s[3]) then error("removed before it exists") end
    kagami.set(self, "ScriptState", {{ values = s }})
end)",
                                                         toString(kDoor)));
    for (int i = 0; i < 20; ++i) {
        world.tick();
        INFO(lastError());
        REQUIRE(world.scriptErrors().empty());
        const Entity first = entityFromPacked(static_cast<std::uint64_t>(value(spawner, 0)));
        REQUIRE(world.registry().alive(first));
        CHECK(transformOf(world, first).position.x == static_cast<double>(i));
        CHECK(value(first, 0) == 100.0); // The message arrives in the next tick.
        CHECK(find("second") == entityFromPacked(static_cast<std::uint64_t>(value(spawner, 2))));
        CHECK_FALSE(world.registry().alive(
            entityFromPacked(static_cast<std::uint64_t>(value(spawner, 1)))));
        CHECK(world.messages().size() == 1);
    }
    // The two doors of the last tick, and the leaf and joint of every removed frame.
    CHECK(world.registry().size() == 1 + 2 + (2 * 40));
}

TEST_CASE_FIXTURE(Fixture, "P-spawn: a prefab that does not fit fails in the script") {
    const auto errorOf = [&](std::string_view call) {
        const Entity entity = script("probe", std::format("function tick(self) {} end", call));
        const std::uint32_t before = world.registry().size();
        world.tick();
        CHECK(world.registry().size() == before);
        REQUIRE(world.apply(RemoveEntity{entity}));
        return lastError();
    };
    const std::string sun = std::format("kagami.spawn('{}')", toString(kSun));
    CHECK(errorOf(sun + sun).contains("at most one Sun"));
    CHECK(errorOf(std::format("kagami.spawn('{}')", toString(kBroken))).contains("manifest"));
    CHECK(errorOf(std::format("kagami.spawn('{}', {{position = {{1e12, 0, 0}}}})", toString(kDoor)))
              .contains("within 1e9 m"));
    CHECK(errorOf("kagami.spawn('door')").contains("GUID"));
    CHECK(errorOf(std::format("for i = 1, 65 do kagami.spawn('{}') end", toString(kDoor)))
              .contains("at most 64"));
    CHECK_FALSE(world.apply(SpawnPrefab{.prefab = kBroken}).has_value());
    auto bare = World::create(Registry{});
    REQUIRE(bare.has_value());
    CHECK_FALSE(bare->apply(SpawnPrefab{.prefab = kDoor}).has_value());
}

TEST_CASE_FIXTURE(Fixture, "what only reaches scripts or the music is not a scene edit") {
    // The renderer drops its history with each new revision: a message per tick kept it noisy.
    const Entity probe = script("probe", "function poke(self) end\nfunction tick(self) end");
    const std::uint64_t revision = world.revision();
    REQUIRE(world.apply(SendMessage{.entity = probe, .name = "poke"}));
    REQUIRE(world.apply(CallUiScript{.entity = probe, .function = "poke"}));
    REQUIRE(world.apply(SetMusic{}));
    CHECK(world.revision() == revision);
    REQUIRE(world.apply(RemoveEntity{probe}));
    CHECK(world.revision() == revision + 1);
}

TEST_CASE_FIXTURE(Fixture, "P-events: messages arrive once, in order, and work as timers") {
    const Entity log = script("log", R"(
function event(self, event)
    local s = kagami.get(self, "ScriptState").values
    s[1] = s[1] * 10 + event.value
    s[2] = kagami.tick()
    kagami.set(self, "ScriptState", { values = s })
end
function tick(self)
    if kagami.tick() == 0 then
        kagami.send(self, "late", { value = 4, delay = 0.1 })
        kagami.send(self, "never", { value = 9, delay = 0.05 })
        kagami.send(self, "first", { value = 1 })
        kagami.send(self, "second", { value = 2, delay = 1 / 60 })
        kagami.cancel(self, "never")
    end
end)");
    REQUIRE(world.apply(SendMessage{.entity = log, .name = "outside", .value = 3.0}));
    world.tick();
    INFO(lastError());
    CHECK(value(log, 0) == 3.0); // A command arrives in the tick that follows it.
    world.tick();
    CHECK(value(log, 0) == 312.0);
    for (int i = 0; i < 4; ++i) {
        world.tick();
    }
    CHECK(value(log, 0) == 312.0);
    world.tick();
    CHECK(value(log, 0) == 3124.0);
    CHECK(value(log, 1) == 6.0);
    CHECK(world.messages().empty());
    CHECK(world.scriptErrors().empty());

    REQUIRE(world.apply(SendMessage{.entity = log, .name = "lost", .delay = 1.0}));
    REQUIRE(world.apply(RemoveEntity{log}));
    CHECK(world.messages().empty());
    CHECK_FALSE(world.apply(SendMessage{.entity = log, .name = "gone"}).has_value());
}

TEST_CASE_FIXTURE(Fixture,
                  "P-events: contacts come before messages, and an error drops everything") {
    const auto ground = world.apply(SpawnEntity{
        .rigidBody = RigidBody{.motion = MotionType::Static, .halfExtents = {5.0F, 0.5F, 5.0F}}});
    REQUIRE(ground.has_value());
    const Entity box = script("box", R"(
order = ""
function event(self, event)
    order ..= if event.kind == "contact" then event.phase else event.kind
end
function tick(self)
    if order == "Entermessage" then
        kagami.set(self, "ScriptState", { values = { 1, 0, 0, 0, 0, 0, 0, 0 } })
    end
end)");
    REQUIRE(world.apply(RemoveEntity{box}));
    Script component;
    std::memcpy(component.name.data(), "box", 3);
    const auto falling = world.apply(
        SpawnEntity{.rigidBody = RigidBody{.motion = MotionType::Dynamic, .reportContacts = 1},
                    .script = component,
                    .scriptState = ScriptState{},
                    .transform = {.position = {0.0, 1.05, 0.0}}});
    REQUIRE(falling.has_value());
    const Entity entity = falling.value_or(CommandResult{}).entity;
    for (int i = 0; i < 60 && world.contacts().empty(); ++i) {
        world.tick();
    }
    REQUIRE_FALSE(world.contacts().empty());
    REQUIRE(world.apply(SendMessage{.entity = entity, .name = "now"}));
    world.tick();
    INFO(lastError());
    CHECK(value(entity, 0) == 1.0);

    const Entity failing = script("failing", std::format(R"(
function event(self, event) end
function tick(self)
    kagami.spawn("{}")
    kagami.send(self, "x")
    kagami.teleport(self, {{ position = {{9, 9, 9}} }})
    kagami.remove({})
    error("stop")
end)",
                                                         toString(kDoor), entity.packed()));
    const std::uint32_t size = world.registry().size();
    world.tick();
    CHECK(lastError().contains("stop"));
    CHECK(world.registry().size() == size);
    CHECK(world.messages().empty());
    CHECK(transformOf(world, failing).position == Vec3d{});
}

TEST_CASE_FIXTURE(Fixture, "a teleport places without interpolation and counts") {
    const auto dropped =
        world.apply(SpawnEntity{.name = "ball",
                                .rigidBody = RigidBody{.motion = MotionType::Dynamic},
                                .transform = {.position = {0.0, 50.0, 0.0}}});
    REQUIRE(dropped.has_value());
    const Entity ball = dropped.value_or(CommandResult{}).entity;
    for (int i = 0; i < 30; ++i) {
        world.tick();
    }
    const Entity mover = script("mover", R"(
function tick(self)
    if kagami.tick() == 30 then
        local ball = kagami.find("ball")
        kagami.teleport(ball, { position = {100, 2, 0} })
        kagami.set(self, "ScriptState", { values =
            { kagami.get(ball, "Transform").position[1], 0, 0, 0, 0, 0, 0, 0 } })
    end
end)");
    world.tick();
    INFO(lastError());
    CHECK(value(mover, 0) == 100.0); // Reads of the handler see it.
    const auto* previous = world.registry().get<PreviousTransform>(ball);
    REQUIRE(previous != nullptr);
    CHECK(previous->teleports == 1);
    CHECK(previous->value.position == Vec3d{100.0, 2.0, 0.0});
    // At rest: one step of falling only.
    CHECK(transformOf(world, ball).position.y > 1.99);
    REQUIRE(world.apply(SetTransform{.entity = ball}));
    CHECK(world.registry().get<PreviousTransform>(ball)->teleports == 2);
}

TEST_CASE_FIXTURE(Fixture, "teleports and writes of a handler apply in the order of the calls") {
    const Entity mover = script("mover", R"(
function tick(self)
    if kagami.tick() == 0 then
        kagami.teleport(self, { position = {10, 0, 0} })
        kagami.set(self, "Transform", { position = {11, 0, 0} })
    else
        kagami.set(self, "Transform", { position = {20, 0, 0} })
        kagami.teleport(self, { position = {21, 0, 0} })
    end
end)");
    world.tick();
    INFO(lastError());
    CHECK(transformOf(world, mover).position.x == 11.0);
    const auto* previous = world.registry().get<PreviousTransform>(mover);
    REQUIRE(previous != nullptr);
    CHECK(previous->teleports == 1);
    CHECK(previous->value.position.x == 10.0); // The write moves it from there.
    world.tick();
    CHECK(transformOf(world, mover).position.x == 21.0);
}

TEST_CASE("P-state: prefabs, messages and teleports roll back and replay") {
    auto jobs = JobSystem::create({.workerCount = 3});
    REQUIRE(jobs.has_value());
    Fixture f;
    f.script("director", std::format(R"(
function event(self, event)
    local s = kagami.get(self, "ScriptState").values
    if s[1] ~= 0 then kagami.remove(s[1]) end
    s[1] = kagami.spawn("{}", {{ position = {{kagami.random() * 10, 0, 0}} }})
    kagami.send(s[1], "add", {{ value = kagami.random(), delay = 0.2 }})
    kagami.send(self, "again", {{ delay = 0.25 }})
    kagami.set(self, "ScriptState", {{ values = s }})
end
function tick(self)
    if kagami.tick() == 0 then kagami.send(self, "again") end
    local leaf = kagami.find("leaf")
    if leaf and kagami.tick() % 7 == 0 then
        kagami.impulse(leaf, {{ 1, 0, 5 }})
    elseif leaf and kagami.tick() % 31 == 0 then
        kagami.teleport(leaf, {{ position = {{kagami.tick(), 1, 0}} }})
    end
end)",
                                     toString(kDoor)));
    for (int i = 0; i < 20; ++i) {
        f.world.tick();
    }
    REQUIRE(f.world.scriptErrors().empty());
    REQUIRE_FALSE(f.world.messages().empty());

    const std::uint64_t before = f.world.stateHash();
    REQUIRE(f.world.begin());
    REQUIRE(f.world.apply(SpawnPrefab{.prefab = kDoor, .name = "extra"}));
    REQUIRE(f.world.apply(SendMessage{.entity = f.find("extra"), .name = "x", .delay = 3.0}));
    CHECK(f.world.stateHash() != before);
    REQUIRE(f.world.rollback());
    CHECK(f.world.stateHash() == before);

    Session session{.start = f.world.snapshot()};
    for (int i = 0; i < 120; ++i) {
        if (i == 50) {
            REQUIRE(f.world.apply(
                SpawnPrefab{.prefab = kDoor, .position = {0.0, 3.0, 0.0}, .state = ScriptState{}}));
        }
        if (i == 60) {
            REQUIRE(f.world.apply(SendMessage{
                .entity = f.find("director"), .name = "extra", .value = 2.0, .delay = 0.1}));
        }
        f.world.tick();
        session.hashes.push_back(f.world.stateHash());
    }
    CHECK(f.world.scriptErrors().empty());
    session.journal = f.world.journal();
    const auto read = readSession(writeSession(session));
    REQUIRE(read.has_value());
    CHECK(read->start.messages.size() == session.start.messages.size());
    for (JobSystem* workers : {static_cast<JobSystem*>(nullptr), jobs->get()}) {
        // A fresh library: nothing depends on what was resident.
        const test::ScratchDir directory("framework");
        const auto library = openLibrary(directory.path());
        const auto replayed = World::replay(read->start, read->journal, session.hashes.size(),
                                            workers, library.get());
        INFO((replayed ? std::string{} : replayed.error().message));
        REQUIRE(replayed.has_value());
        CHECK(*replayed == session.hashes);
    }

    Snapshot damaged = session.start;
    damaged.messages.front().to = {};
    CHECK_FALSE(World::create(damaged, nullptr, f.library.get()).has_value());
}

} // namespace
} // namespace kagami::runtime
