// SPDX-License-Identifier: Apache-2.0
// Physics from Luau (docs/physics.md §7.2): queries, contacts, characters, impulses and motors.
#include "collision_fixture.hpp"
#include "scratch_dir.hpp"

#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

World makeWorld(SimulationLibrary* collision = nullptr) {
    auto world = World::create(Registry{}, nullptr, collision);
    REQUIRE(world.has_value());
    world->setJournaling(true);
    return std::move(*world);
}

Entity spawn(World& world, const SpawnEntity& command) {
    const auto result = world.apply(command);
    INFO((result ? std::string{} : result.error().message));
    REQUIRE(result.has_value());
    return result.value_or(CommandResult{}).entity;
}

void load(World& world, const std::string& source) {
    const auto loaded = world.apply(SetScript{.name = "s", .source = source});
    INFO((loaded ? std::string{} : loaded.error().message));
    REQUIRE(loaded.has_value());
}

/// An entity whose script "s" keeps numbers in its ScriptState.
SpawnEntity scripted() {
    Script script;
    script.name = {"s"};
    return {.name = "script", .script = script, .scriptState = ScriptState{}};
}

RigidBody still(const Vec3& half) {
    return {.motion = MotionType::Static, .halfExtents = half};
}

ScriptState stateOf(const World& world, Entity entity) {
    const auto* state = world.registry().get<ScriptState>(entity);
    REQUIRE(state != nullptr);
    return *state;
}

/// A tick(self) that runs `body`, which fills `v`, the ScriptState values.
std::string handler(std::string_view body) {
    return std::format("function tick(self)\n"
                       "  local v = kagami.get(self, 'ScriptState').values\n"
                       "  {}\n"
                       "  kagami.set(self, 'ScriptState', {{ values = v }})\n"
                       "end",
                       body);
}

/// Runs `body` once in `world` and returns the values it left.
ScriptState evaluate(World& world, std::string_view body) {
    load(world, handler(body));
    const Entity entity = spawn(world, scripted());
    const std::size_t errors = world.scriptErrors().size();
    world.tick();
    INFO((world.scriptErrors().empty() ? std::string{} : world.scriptErrors().back().message));
    REQUIRE(world.scriptErrors().size() == errors);
    const ScriptState state = stateOf(world, entity);
    REQUIRE(world.apply(RemoveEntity{.entity = entity}).has_value());
    return state;
}

/// The message with which `body` fails.
std::string failure(World& world, std::string_view body) {
    load(world, handler(body));
    const Entity entity = spawn(world, scripted());
    world.tick();
    REQUIRE_FALSE(world.scriptErrors().empty());
    REQUIRE(world.scriptErrors().back().entity == entity);
    REQUIRE(world.apply(RemoveEntity{.entity = entity}).has_value());
    return world.scriptErrors().back().message;
}

double idOf(Entity entity) {
    return static_cast<double>(entity.packed());
}

Vec3d positionOf(const World& world, Entity entity) {
    const auto* transform = world.registry().get<Transform>(entity);
    REQUIRE(transform != nullptr);
    return transform->position;
}

} // namespace

TEST_CASE("scripts cast rays, sweep shapes and find overlaps") {
    const test::ScratchDir dir("script-queries");
    const auto library = test::CollisionAssets(dir.path()).open();
    World world = makeWorld(library.get());
    const Entity rink = spawn(world, {.rigidBody = RigidBody{.motion = MotionType::Static,
                                                             .shape = ShapeKind::Collider,
                                                             .collider = test::kIceSheet}});
    const Entity crate = spawn(world, {.rigidBody = still({0.5F, 0.5F, 0.5F}),
                                       .transform = {.position = {3.0, 0.5, 0.0}}});
    RigidBody zone = still({1.0F, 1.0F, 1.0F});
    zone.role = BodyRole::Sensor;
    zone.groups = 4;
    const Entity sensor =
        spawn(world, {.rigidBody = zone, .transform = {.position = {3.0, 4.0, 0.0}}});

    // The direction need not be a unit vector.
    const ScriptState ray = evaluate(world, R"(
        local hit = kagami.raycast({0, 5, 0}, {0, -3, 0}, 10)
        v[1], v[2], v[3] = hit.id, hit.distance, hit.position[2]
        v[4] = hit.normal[2]
        v[5] = hit.surface == "ice" and 1 or 0
        v[6] = kagami.raycast({0, 5, 0}, {0, 1, 0}, 10) == nil and 1 or 0
        v[7] = kagami.raycast({3, 5, 0}, {0, -1, 0}, 10).surface == nil and 1 or 0)");
    CHECK(ray.values[0] == idOf(rink));
    CHECK(ray.values[1] == doctest::Approx(5.0));
    CHECK(ray.values[2] == doctest::Approx(0.0));
    CHECK(ray.values[3] == doctest::Approx(1.0));
    CHECK((ray.values[4] == 1.0 && ray.values[5] == 1.0 && ray.values[6] == 1.0));

    const ScriptState filtered = evaluate(world, std::format(R"(
        local function id(filter)
            local hit = kagami.raycast({{3, 9, 0}}, {{0, -1, 0}}, 20, filter)
            return hit and hit.id or -1
        end
        v[1] = id()
        v[2] = id({{ sensors = true }})
        v[3] = id({{ sensors = true, groups = 4 }})
        v[4] = id({{ ignore = {0} }})
        v[5] = id({{ ignore = {{ {0}, {1} }}, characters = false }}))",
                                                             crate.packed(), rink.packed()));
    CHECK(filtered.values[0] == idOf(crate));
    CHECK(filtered.values[1] == idOf(sensor));
    CHECK(filtered.values[2] == idOf(sensor));
    CHECK(filtered.values[3] == idOf(rink));
    CHECK(filtered.values[4] == -1.0);

    const ScriptState shapes = evaluate(world, R"(
        local ball = { shape = "Sphere", radius = 0.25 }
        local hit = kagami.sweep(ball, {0, 0.5, 0}, {9, 0, 0})
        v[1], v[2], v[3] = hit.id, hit.distance, hit.normal[1]
        v[4] = kagami.sweep(ball, {0, 0.5, 0}, {1, 0, 0}) == nil and 1 or 0
        local found = kagami.overlap({ halfExtents = {1, 1, 1} }, {3, 0.5, 0})
        v[5], v[6], v[7] = #found, found[1], found[2]
        v[8] = #kagami.overlap(ball, {3, 4, 0}))");
    CHECK(shapes.values[0] == idOf(crate));
    CHECK(shapes.values[1] == doctest::Approx(2.25).epsilon(1e-3));
    CHECK(shapes.values[2] == doctest::Approx(-1.0));
    CHECK(shapes.values[3] == 1.0);
    CHECK(shapes.values[4] == 2.0);
    CHECK(shapes.values[5] == idOf(rink));
    CHECK(shapes.values[6] == idOf(crate));
    CHECK(shapes.values[7] == 0.0);
}

TEST_CASE("physics functions refuse what they cannot use") {
    World world = makeWorld();
    const Entity wall = spawn(world, {.rigidBody = still({1.0F, 1.0F, 1.0F})});
    const Entity crate =
        spawn(world, {.rigidBody = RigidBody{}, .transform = {.position = {0.0, 1.5, 0.0}}});
    const auto fails = [&world](std::string_view body, std::string_view reason) {
        const std::string message = failure(world, body);
        INFO(body << " -> " << message);
        CHECK(message.contains(reason));
    };
    fails("kagami.raycast({0, 0}, {0, 1, 0}, 1)", "origin must be {x, y, z}");
    fails("kagami.raycast({0, 0, 0/0}, {0, 1, 0}, 1)", "three finite numbers");
    fails("kagami.raycast({0, 0, 0}, {0, 0, 0}, 1)", "must not be zero");
    fails("kagami.raycast({0, 0, 0}, {0, 1, 0}, -1)", "non-negative");
    fails("kagami.raycast({0, 0, 0}, {0, 1, 0}, 1, { sensor = true })", "a query filter has");
    fails("kagami.raycast({0, 0, 0}, {0, 1, 0}, 1, { groups = 32768 })", "groups must be");
    fails("kagami.raycast({0, 0, 0}, {0, 1, 0}, 1, { groups = 1.5 })", "groups must be");
    fails("kagami.raycast({0, 0, 0}, {0, 1, 0}, 1e100)", "up to 1e9 m");
    fails("kagami.raycast({0, 0, 0}, {0, 1, 0}, 1, 5)", "a query filter is a table");
    fails("kagami.sweep({ shape = 'Collider' }, {0, 0, 0}, {0, 1, 0})", "Box, Sphere and Capsule");
    fails("kagami.overlap({ radius = 0, shape = 'Sphere' }, {0, 0, 0})", "shape sizes");
    fails(std::format("kagami.impulse({}, {{0, 1, 0}})", wall.packed()), "Dynamic RigidBody");
    fails(std::format("kagami.impulse({}, {{0, 1e10, 0}})", crate.packed()), "at most 1e9");
    fails(std::format("kagami.impulse({}, {{0, 1, 0}}, {{1e5, 0, 0}})", crate.packed()),
          "within 10 km");
    // Queries count against the instruction budget.
    fails("while true do kagami.raycast({0, 0, 0}, {0, 1, 0}, 1) end", "instruction budget");
}

TEST_CASE("scripts read contacts, seen from their entity") {
    const test::ScratchDir dir("script-contacts");
    const auto library = test::CollisionAssets(dir.path()).open();
    World world = makeWorld(library.get());
    const Entity rink = spawn(world, {.rigidBody = RigidBody{.motion = MotionType::Static,
                                                             .shape = ShapeKind::Collider,
                                                             .collider = test::kIceSheet}});
    load(world, handler(R"(
        for _, event in kagami.contacts(self) do
            if event.phase == "Enter" then
                v[1], v[2], v[3] = v[1] + 1, event.id, event.normal[2]
                v[4] = event.impulse
                v[5] = event.surface == "ice" and not event.sensor and 1 or 0
                v[6] = event.position[2]
            elseif event.phase == "Exit" then
                v[7] += 1
            end
        end)"));
    SpawnEntity ball = scripted();
    ball.rigidBody = RigidBody{.shape = ShapeKind::Sphere, .radius = 0.25F, .reportContacts = 1};
    ball.transform.position = {0.0, 1.0, 0.0};
    const Entity entity = spawn(world, ball);
    for (int tick = 0; tick < 60; ++tick) {
        world.tick();
    }
    REQUIRE(world.scriptErrors().empty());
    const ScriptState landed = stateOf(world, entity);
    CHECK(landed.values[0] == 1.0);
    CHECK(landed.values[1] == idOf(rink));
    CHECK(landed.values[2] == doctest::Approx(-1.0));
    CHECK(landed.values[3] > 100.0); // 65 kg at 3.8 m/s.
    CHECK(landed.values[4] == 1.0);
    CHECK(landed.values[5] == doctest::Approx(0.0).epsilon(0.05));
    REQUIRE(world.apply(RemoveEntity{.entity = rink}).has_value());
    world.tick(); // The Exit is an event of this step ...
    world.tick(); // ... which scripts see in the next one.
    CHECK(stateOf(world, entity).values[6] == 1.0);
}

TEST_CASE("a script steers its character by what it stands on") {
    World world = makeWorld();
    const Entity floor = spawn(world, {.rigidBody = still({9.0F, 0.5F, 9.0F}),
                                       .transform = {.position = {0.0, -0.5, 0.0}}});
    load(world, handler(R"(
        local me = kagami.character(self)
        v[1] = me.ground == "OnGround" and me.groundId or -1
        v[2], v[3] = me.groundNormal[2], me.halfHeight
        if me.ground == "OnGround" then v[4] += 1 end
        kagami.set(self, "CharacterInput", { velocity = {1, 0, 0}, jumpSpeed = v[4] == 30 and 3 or 0 })
        v[5] = math.max(v[5], me.velocity[2])
        v[6] = kagami.character(0) == nil and 1 or 0)"));
    SpawnEntity walker = scripted();
    walker.character = Character{};
    const Entity entity = spawn(world, walker);
    // Scripts write a component that exists: the first command creates it.
    REQUIRE(world.apply(SetCharacterInput{.entity = entity, .input = {}}).has_value());
    for (int tick = 0; tick < 120; ++tick) {
        world.tick();
    }
    INFO((world.scriptErrors().empty() ? std::string{} : world.scriptErrors().back().message));
    REQUIRE(world.scriptErrors().empty());
    const ScriptState state = stateOf(world, entity);
    CHECK(state.values[0] == idOf(floor));
    CHECK(state.values[1] == doctest::Approx(1.0));
    CHECK(state.values[2] == doctest::Approx(0.6));
    CHECK(state.values[4] > 2.5); // It jumped.
    CHECK(state.values[5] == 1.0);
    CHECK(positionOf(world, entity).x == doctest::Approx(2.0).epsilon(0.05));
}

TEST_CASE("impulses act in the tick of the script, unless its handler fails") {
    World world = makeWorld();
    const Entity crate = spawn(world, {.rigidBody = RigidBody{.gravityFactor = 0.0F}});
    evaluate(world, std::format("kagami.impulse({}, {{6000, 0, 0}})", crate.packed()));
    // 1000 kg at 6 m/s for one tick.
    CHECK(positionOf(world, crate).x == doctest::Approx(0.1).epsilon(0.01));
    evaluate(world, std::format("kagami.impulse({}, {{-6000, 0, 0}})", crate.packed()));
    const double stopped = positionOf(world, crate).x;
    failure(world, std::format("kagami.impulse({}, {{6000, 0, 0}}) error('late')", crate.packed()));
    CHECK(positionOf(world, crate).x == doctest::Approx(stopped).epsilon(0.01));
    // Off center, it turns the crate.
    evaluate(world, std::format("local p = kagami.get({0}, 'Transform').position\n"
                                "kagami.impulse({0}, {{0, 0, 900}}, {{p[1] + 0.5, p[2], p[3]}})",
                                crate.packed()));
    for (int tick = 0; tick < 30; ++tick) {
        world.tick();
    }
    CHECK(world.registry().get<Transform>(crate)->rotation.y < -0.1F);
}

TEST_CASE("dynamic body controls steer velocity and roll back failed handlers") {
    World world = makeWorld();
    const Entity crate =
        spawn(world, {.rigidBody = RigidBody{
                          .linearDamping = 0.0F, .angularDamping = 0.0F, .gravityFactor = 0.0F}});
    evaluate(world, std::format(R"(
        kagami.impulse({0}, {{6000, 0, 0}})
        kagami.angular_impulse({0}, {{0, 0, 100}})
    )",
                                crate.packed()));
    const auto before = evaluate(world, std::format(R"(
        local body = kagami.body_velocity({})
        v[1], v[2] = body.linear[1], body.angular[3]
    )",
                                                    crate.packed()));
    CHECK(before.values[0] == doctest::Approx(6.0));
    CHECK(before.values[1] > 0.0);
    const auto beforeTurn = world.registry().get<Transform>(crate)->rotation;
    const auto turned =
        evaluate(world, std::format("v[1] = kagami.turn_body({}, 0.1) and 1 or 0", crate.packed()));
    CHECK(turned.values[0] == 1.0);
    CHECK(world.registry().get<Transform>(crate)->rotation.y > beforeTurn.y);
    const auto readVelocities = [&] {
        return evaluate(world, std::format(R"(
            local body = kagami.body_velocity({})
            v[1], v[2], v[3] = body.linear[1], body.linear[2], body.linear[3]
            v[4], v[5], v[6] = body.angular[1], body.angular[2], body.angular[3]
        )",
                                           crate.packed()));
    };
    const auto after = readVelocities();
    CHECK(after.values[0] == doctest::Approx(5.970025).epsilon(0.001));
    CHECK(after.values[2] == doctest::Approx(-0.599).epsilon(0.01));
    CHECK(after.values[3] > 0.0);
    CHECK(after.values[5] > 0.0);
    CHECK(failure(world, std::format(R"(
        assert(kagami.turn_body({0}, -0.1))
        kagami.angular_impulse({0}, {{0, 1000, 0}})
        error('late')
    )",
                                     crate.packed()))
              .contains("late"));
    const auto rolledBack = readVelocities();
    for (std::size_t axis = 0; axis < 6; ++axis) {
        CHECK(rolledBack.values[axis] == doctest::Approx(after.values[axis]).epsilon(0.01));
    }
    CHECK(failure(world, std::format("kagami.turn_body({}, 1)", crate.packed())).contains("yaw"));
    CHECK(failure(world, std::format("kagami.turn_body({0}, 0.1) kagami.turn_body({0}, 0.1)",
                                     crate.packed()))
              .contains("one pose change"));
    CHECK(failure(world, std::format("assert(kagami.turn_body({0}, 0.1)) kagami.teleport({0}, {{ "
                                     "position = {{0, 0, 0}} }})",
                                     crate.packed()))
              .contains("cannot be combined"));
    CHECK(
        failure(world,
                std::format(
                    "kagami.teleport({0}, {{ position = {{0, 0, 0}} }}) kagami.turn_body({0}, 0.1)",
                    crate.packed()))
            .contains("one pose change"));
    const auto fixed = spawn(world, {.rigidBody = still({0.1F, 0.1F, 0.1F}),
                                     .transform = {.position = {10.0, 0.0, 0.0}}});
    CHECK(failure(world, std::format("kagami.angular_impulse({}, {{1, 0, 0}})", fixed.packed()))
              .contains("Dynamic RigidBody"));
}

TEST_CASE("script form changes preserve motion and reject collisions") {
    World world = makeWorld();
    const Guid firstModel{.high = 4, .low = 1};
    const Guid secondModel{.high = 4, .low = 2};
    const Entity crate = spawn(world, {.model = firstModel,
                                       .rigidBody = RigidBody{.halfExtents = {0.25F, 0.25F, 0.25F},
                                                              .linearDamping = 0.0F,
                                                              .gravityFactor = 0.0F}});
    const Entity form = spawn(world, {.model = secondModel,
                                      .rigidBody = still({0.8F, 0.4F, 0.3F}),
                                      .transform = {.position = {10.0, 0.0, 0.0}}});
    const Entity wall = spawn(world, {.rigidBody = still({0.1F, 1.0F, 1.0F}),
                                      .transform = {.position = {0.65, 0.0, 0.0}}});
    const std::string change =
        std::format("kagami.copy_body_form({}, {})", crate.packed(), form.packed());
    CHECK(evaluate(world, "v[1] = " + change + " and 1 or 0").values[0] == 0.0);
    CHECK(world.registry().get<Model>(crate)->asset == firstModel);
    REQUIRE(world.apply(RemoveEntity{.entity = wall}).has_value());
    CHECK(failure(world, "assert(" + change + ") error('late')").contains("late"));
    CHECK(world.registry().get<Model>(crate)->asset == firstModel);
    evaluate(world, std::format("kagami.impulse({}, {{125, 0, 0}})", crate.packed()));
    const Vec3d start = positionOf(world, crate);
    CHECK(evaluate(world, "v[1] = " + change + " and 1 or 0").values[0] == 1.0);
    CHECK(world.registry().get<Model>(crate)->asset == secondModel);
    CHECK(world.registry().get<RigidBody>(crate)->halfExtents.x == 0.8F);
    CHECK(world.registry().get<RigidBody>(crate)->motion == MotionType::Dynamic);
    CHECK(positionOf(world, crate).x - start.x == doctest::Approx(1.0 / 60.0).epsilon(0.01));
}

TEST_CASE("turning a dynamic body rejects blocked placement") {
    World world = makeWorld();
    const Entity body = spawn(
        world, {.rigidBody = RigidBody{.halfExtents = {1.0F, 0.25F, 0.1F}, .gravityFactor = 0.0F}});
    spawn(world,
          {.rigidBody = still({0.2F, 1.0F, 0.05F}), .transform = {.position = {0.9, 0.0, -0.175}}});
    const auto before = world.registry().get<Transform>(body)->rotation;
    const auto turned =
        evaluate(world, std::format("v[1] = kagami.turn_body({}, 0.1) and 1 or 0", body.packed()));
    CHECK(turned.values[0] == 0.0);
    CHECK(world.registry().get<Transform>(body)->rotation == before);
}

TEST_CASE("form changes reject animated targets") {
    World world = makeWorld();
    const Guid firstModel{.high = 4, .low = 1};
    const Entity body = spawn(world, {.model = firstModel,
                                      .rigidBody = RigidBody{.gravityFactor = 0.0F},
                                      .animator = Animator{}});
    const Entity form = spawn(world, {.model = Guid{.high = 4, .low = 2},
                                      .rigidBody = still({0.8F, 0.4F, 0.3F}),
                                      .transform = {.position = {10.0, 0.0, 0.0}}});
    CHECK(failure(world, std::format("kagami.copy_body_form({}, {})", body.packed(), form.packed()))
              .contains("unanimated"));
    CHECK(world.registry().get<Model>(body)->asset == firstModel);
}

TEST_CASE("dynamic body controls replay deterministically") {
    World world = makeWorld();
    SpawnEntity body = scripted();
    body.rigidBody = RigidBody{.gravityFactor = 0.0F};
    body.model = Guid{.high = 4, .low = 1};
    const Entity form = spawn(world, {.model = Guid{.high = 4, .low = 2},
                                      .rigidBody = still({0.8F, 0.4F, 0.3F}),
                                      .transform = {.position = {10.0, 0.0, 0.0}}});
    load(world, std::format(R"(
        function tick(self)
            if kagami.tick() == 3 then
                assert(kagami.copy_body_form(self, {}))
            else
                assert(kagami.turn_body(self, 0.02))
            end
            kagami.angular_impulse(self, {{0, 0, 5}})
            kagami.impulse(self, {{5, 0, 0}})
        end
    )",
                            form.packed()));
    spawn(world, body);
    const Snapshot start = world.snapshot();
    const std::size_t from = world.journal().size();
    std::vector<std::uint64_t> hashes;
    for (int tick = 0; tick < 20; ++tick) {
        world.tick();
        hashes.push_back(world.stateHash());
    }
    INFO((world.scriptErrors().empty() ? std::string{} : world.scriptErrors().back().message));
    REQUIRE(world.scriptErrors().empty());
    const std::vector<JournalEntry> journal(
        world.journal().begin() + static_cast<std::ptrdiff_t>(from), world.journal().end());
    CHECK(World::replay(start, journal, hashes.size()).value_or(std::vector<std::uint64_t>{}) ==
          hashes);
}

namespace {

/// A door on a motorized hinge that a script opens when a crate, which it pushes, comes near.
struct Doorway {
    World world = makeWorld();
    Entity door;
    Entity hinge;

    Doorway() {
        spawn(world, {.rigidBody = still({9.0F, 0.5F, 9.0F}),
                      .transform = {.position = {0.0, -0.5, 0.0}}});
        door = spawn(world, {.rigidBody = RigidBody{.halfExtents = {0.5F, 1.0F, 0.05F}},
                             .transform = {.position = {0.5, 1.1, 0.0}}});
        const Entity crate =
            spawn(world, {.rigidBody = RigidBody{.halfExtents = {0.2F, 0.2F, 0.2F}},
                          .transform = {.position = {0.5, 0.2, 4.0}}});
        load(world, std::format(R"(
            function tick(self)
                local crate = {0}
                if kagami.tick() % 30 == 0 then kagami.impulse(crate, {{0, 0, -100}}) end
                local near = kagami.raycast({{0.5, 0.2, 0.3}}, {{0, 0, 1}}, 2, {{ ignore = {1} }})
                kagami.set(self, "Joint", {{ motorTarget = near and 1.2 or 0 }})
            end)",
                                crate.packed(), door.packed()));
        SpawnEntity motor = scripted();
        motor.joint = Joint{.a = door,
                            .anchorA = {-0.5, 0.0, 0.0},
                            .anchorB = {0.0, 1.1, 0.0},
                            .kind = JointKind::Hinge,
                            .motor = JointMotor::Position,
                            .motorLimit = 5000.0F,
                            .frequency = 2.0F};
        hinge = spawn(world, motor);
    }
};

} // namespace

TEST_CASE("a script drives a joint motor and nothing else of the joint") {
    Doorway scene;
    World& world = scene.world;
    world.tick();
    CHECK(world.registry().get<Joint>(scene.hinge)->motorTarget == 0.0F);
    const Snapshot start = world.snapshot();
    const std::size_t from = world.journal().size();
    std::vector<std::uint64_t> hashes;
    for (int tick = 0; tick < 240; ++tick) {
        world.tick();
        hashes.push_back(world.stateHash());
    }
    INFO((world.scriptErrors().empty() ? std::string{} : world.scriptErrors().back().message));
    REQUIRE(world.scriptErrors().empty());
    CHECK(world.registry().get<Joint>(scene.hinge)->motorTarget == 1.2F);
    CHECK(positionOf(world, scene.door).x < 0.3); // Open.
    // Queries, impulses and motors replay from a rebuilt physics world.
    const std::vector<JournalEntry> journal(
        world.journal().begin() + static_cast<std::ptrdiff_t>(from), world.journal().end());
    CHECK(World::replay(start, journal, hashes.size()).value_or(std::vector<std::uint64_t>{}) ==
          hashes);

    load(world, "function tick(self) kagami.set(self, 'Joint', { limitMax = 3 }) end");
    world.tick();
    REQUIRE_FALSE(world.scriptErrors().empty());
    CHECK(world.scriptErrors().back().message.contains("scripts change only motor"));
    load(world, "function tick(self) kagami.set(self, 'Joint', { frequency = 0 }) end");
    world.tick();
    CHECK(world.scriptErrors().back().message.contains("needs frequency > 0"));
}

TEST_CASE("a script that repeats a motor setting lets the bodies sleep") {
    Doorway scene;
    World& world = scene.world;
    load(world, "function tick(self) kagami.set(self, 'Joint', { motorTarget = 0 }) end");
    for (int tick = 0; tick < 200; ++tick) {
        world.tick();
    }
    REQUIRE(world.scriptErrors().empty());
    const std::uint64_t before = world.stateHash();
    for (int tick = 0; tick < 20; ++tick) {
        world.tick();
    }
    CHECK(world.stateHash() == before);
}

TEST_CASE("SetCharacter keeps place, velocity and crouch") {
    World world = makeWorld();
    spawn(world,
          {.rigidBody = still({9.0F, 0.5F, 9.0F}), .transform = {.position = {0.0, -0.5, 0.0}}});
    const Entity walker = spawn(world, {.character = Character{}, //
                                        .transform = {.position = {0.0, 3.0, 0.0}}});
    for (int tick = 0; tick < 20; ++tick) {
        world.tick();
    }
    const Snapshot start = world.snapshot();
    const auto state = [&] {
        const auto found = world.characterState(walker);
        REQUIRE(found.has_value());
        return found.value_or(CharacterState{});
    };
    const Vec3d place = positionOf(world, walker);
    const float falling = state().velocity.y;
    CHECK(falling < -3.0F);
    REQUIRE(world.apply(SetCharacter{.entity = walker, .character = {.radius = 0.4F}}).has_value());
    CHECK(state().velocity.y == falling);
    CHECK(positionOf(world, walker) == place);
    CHECK_FALSE(
        world.apply(SetCharacter{.entity = walker, .character = {.radius = -1.0F}}).has_value());

    std::vector<std::uint64_t> hashes;
    for (int tick = 0; tick < 120; ++tick) {
        if (tick == 60) {
            REQUIRE(world.apply(SetCharacterInput{.entity = walker, .input = {.halfHeight = 0.2F}})
                        .has_value());
        }
        if (tick == 80) {
            REQUIRE(world.apply(SetCharacter{.entity = walker, .character = {.groups = 2}})
                        .has_value());
            CHECK(state().halfHeight == 0.2F);
            CHECK(state().ground == physics::GroundState::OnGround);
        }
        world.tick();
        hashes.push_back(world.stateHash());
    }
    CHECK(positionOf(world, walker).y == doctest::Approx(0.0).epsilon(0.05));
    const Session session{.start = start, .journal = world.journal(), .hashes = hashes};
    const auto read = readSession(writeSession(session));
    REQUIRE(read.has_value());
    CHECK(World::replay(read->start, read->journal, hashes.size())
              .value_or(std::vector<std::uint64_t>{}) == hashes);
}

} // namespace kagami::runtime
