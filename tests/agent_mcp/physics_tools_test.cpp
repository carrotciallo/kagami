// SPDX-License-Identifier: Apache-2.0
// MCP physics tools without a GPU: filtered queries, sweeps, contacts, characters and joints
// (docs/physics.md §7.3).
#include "collision_fixture.hpp"
#include "room_fixture.hpp"
#include "scratch_dir.hpp"

#include <doctest/doctest.h>

#include <cstdint>
#include <format>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <vector>

namespace kagami::agent_mcp {
namespace {

std::uint64_t spawned(Room& room, std::string_view arguments) {
    return Room::number(room.ok("entity_spawn", arguments), "id");
}

const runtime::Joint& jointOf(const Room& room, std::uint64_t id) {
    const auto* joint = room.world.registry().get<runtime::Joint>(runtime::entityFromPacked(id));
    REQUIRE(joint != nullptr);
    return *joint;
}

TEST_CASE("sim_step reports a physics overflow and stops at the failing tick") {
    Room room;
    // 270 overlapping dynamic boxes exceed the default 32,768 contact constraints.
    std::vector<std::uint64_t> crates;
    for (int i = 0; i < 270; ++i) {
        const int layer = i / 90;
        crates.push_back(room.spawnBox(std::format("crate{}", i), (i % 9) * 0.01,
                                       ((i / 9) % 10) * 0.01, layer * 0.01, true));
    }
    const auto first = room.error("sim_step", R"({"ticks":3})");
    const auto& failure = room.world.physicsError();
    REQUIRE(failure);
    if (failure) { // clang-tidy does not see through REQUIRE.
        CHECK(first.contains(failure->message));
    }
    CHECK(Room::number(first, "tick") == 1);
    CHECK(Room::number(first, "ticks_done") == 1);
    CHECK_FALSE(room.world.ticking());

    // The error does not block the next call: the scene can be fixed and stepped on.
    for (const std::uint64_t id : crates) {
        room.ok("entity_remove", std::format(R"({{"id":{}}})", id));
    }
    CHECK(Room::number(room.ok("sim_step", R"({"ticks":3})"), "ticks_done") == 3);
    CHECK_FALSE(room.world.physicsError().has_value());
}

TEST_CASE("sim_step still steps a manually paused world") {
    Room room;
    room.world.setPaused(true);
    CHECK(Room::number(room.ok("sim_step", R"({"ticks":2})"), "ticks_done") == 2);
    CHECK_FALSE(room.world.ticking());
}

TEST_CASE("a filter narrows geometric queries") {
    Room room;
    const std::uint64_t floor = floorOf(room);
    room.spawnBox("crate", 0.0, 0.5, 0.0, false);
    spawned(room, R"({"name":"walker","components":{"Transform":{"position":[0,1,0]},)"
                  R"("Character":{"groups":2}}})");
    spawned(room, R"({"name":"zone","components":{"Transform":{"position":[0,4,0]},)"
                  R"("RigidBody":{"motion":"Static","role":"Sensor"}}})");
    const auto below = [&room](std::string_view filter) {
        return room.ok(
            "query_raycast",
            std::format(R"({{"origin":[0,9,0],"direction":[0,-1,0],"filter":{}}})", filter));
    };
    CHECK(below("{}").contains("walker"));
    CHECK(below(R"({"sensors":true})").contains("zone"));
    CHECK(below(R"({"characters":false})").contains("crate"));
    CHECK(below(R"({"groups":1})").contains("crate"));
    CHECK(below(R"({"ignore":["walker","crate"]})").contains("floor"));
    CHECK(below(std::format(R"({{"ignore":["walker","crate",{}]}})", floor)) == R"({"hit":false})");
    const std::string inside =
        room.ok("query_overlap",
                R"({"center":[0,1,0],"half_extents":[0.1,3.5,0.1],"filter":{"ignore":["floor"]}})");
    CHECK(inside.contains("crate"));
    CHECK(inside.contains("walker"));
    CHECK_FALSE(inside.contains("floor"));
    CHECK_FALSE(inside.contains("zone"));
    for (const std::string_view bad : {R"({"groups":32768})", R"({"sensors":1})",
                                       R"({"ignore":"crate"})", R"({"sensor":true})", "[]"}) {
        CHECK(
            room.error("query_raycast",
                       std::format(R"({{"origin":[0,9,0],"direction":[0,-1,0],"filter":{}}})", bad))
                .contains("filter"));
    }
    CHECK(room.error("query_overlap",
                     R"({"center":[0,0,0],"half_extents":[1,1,1],"filter":{"ignore":["nobody"]}})")
              .contains("no entity named"));
}

TEST_CASE("query_sweep moves a shape and names the surface it meets") {
    const test::ScratchDir dir("mcp-sweep");
    const auto library = test::CollisionAssets(dir.path()).open();
    Room room({}, library.get());
    spawned(room, std::format(R"({{"name":"rink","components":{{"RigidBody":{{"motion":"Static",)"
                              R"("shape":"Collider","collider":"{}"}}}}}})",
                              toString(test::kIceSheet)));
    const std::string hit = room.ok("query_sweep", R"({"shape":{"shape":"Sphere","radius":0.25},)"
                                                   R"("origin":[1,3,0],"displacement":[0,-9,0]})");
    CHECK(hit.contains("rink"));
    CHECK(hit.contains(R"("surface":"ice")"));
    CHECK(hit.contains(R"("distance":2.7)"));
    // Lying on its side, the capsule is only 0.5 m high.
    const std::string lying =
        room.ok("query_sweep", R"({"shape":{"shape":"Capsule","radius":0.25,"halfHeight":1},)"
                               R"("origin":[0,1,0],"displacement":[0,-0.7,0],)"
                               R"("rotation":[0,0,0.70710678,0.70710678]})");
    CHECK(lying == R"({"hit":false})");
    CHECK(room.error("query_sweep",
                     R"({"shape":{"shape":"Collider"},"origin":[0,1,0],"displacement":[0,1,0]})")
              .contains("Box, Sphere, Capsule"));
    CHECK(room.error("query_sweep", R"({"origin":[0,1,0],"displacement":[0,1,0]})")
              .contains("shape"));
    CHECK(room.error("query_sweep",
                     R"({"shape":{"shape":"Box"},"origin":[0,1,0],"displacement":[1e100,0,0]})")
              .contains("up to 1e9 m"));
    CHECK(room.error("query_raycast", R"({"origin":[1e100,0,0],"direction":[0,1,0]})")
              .contains("within 1e9 m"));
    CHECK(room.error("query_sweep", R"({"shape":{"shape":"Box"},"origin":[0,1,0]})")
              .contains("displacement"));
}

TEST_CASE("physics_contacts lists the events of the last tick") {
    Room room;
    floorOf(room);
    const std::uint64_t crate =
        spawned(room, R"({"name":"crate","components":{"Transform":{"position":[0,0.52,0]},)"
                      R"("RigidBody":{"reportContacts":1}}})");
    std::string events;
    for (int i = 0; i < 30 && !events.contains("Enter"); ++i) {
        room.world.tick();
        events = room.ok("physics_contacts");
    }
    CHECK(events.contains(R"("name_a":"floor")"));
    CHECK(events.contains(R"("name_b":"crate")"));
    CHECK(events.contains(R"("total":1)"));
    CHECK(room.ok("physics_contacts", R"({"id":"crate"})").contains("Enter"));
    const std::uint64_t other = room.spawnBox("other", 9.0, 9.0, 9.0, false);
    CHECK(room.ok("physics_contacts", std::format(R"({{"id":{}}})", other))
              .contains(R"("contacts":[])"));
    room.ok("entity_remove", std::format(R"({{"id":{}}})", crate));
    room.world.tick();
    CHECK(room.ok("physics_contacts").contains("Exit"));
}

TEST_CASE("the navigation tools make a mesh, ask it for a path and send an agent along it") {
    Room room;
    constexpr std::string_view kQuery = R"({"from":[-3,0,0],"to":[3,0,0]})";
    CHECK(room.error("query_path", kQuery).contains("navigation_set"));
    room.ok("navigation_set", R"({"value":{"active":1}})");
    CHECK(room.error("query_path", kQuery).contains("walkable ground"));
    floorOf(room);
    const std::string straight = room.ok("query_path", kQuery);
    CHECK(straight.contains(R"("reached":true)"));
    CHECK(straight.contains(R"("length":6.0)"));

    const std::uint64_t gate =
        spawned(room, R"({"name":"gate","components":{"Transform":{"position":[0,1,0]},)"
                      R"("NavBlocker":{"halfExtents":[0.2,1,1000]}}})");
    CHECK(room.ok("query_path", kQuery).contains(R"("reached":false)"));
    room.ok("nav_blocker_set", std::format(R"({{"id":{},"value":{{"active":0}}}})", gate));
    CHECK(room.ok("query_path", kQuery) == straight);

    const std::uint64_t walker =
        spawned(room, R"({"name":"walker","components":{"Transform":{"position":[-3,0,0]},)"
                      R"("Character":{}}})");
    room.ok("nav_agent_set",
            std::format(R"({{"id":{},"value":{{"active":1,"goal":[3,0,0],"speed":4}}}})", walker));
    room.ok("sim_step", R"({"ticks":120})");
    CHECK(room.world.registry().get<runtime::NavAgent>(runtime::entityFromPacked(walker))->status ==
          runtime::NavStatus::Arrived);

    CHECK(room.error("query_path", R"({"from":[0,0,0]})").contains("to"));
    CHECK(room.error("query_path", R"({"from":[0,0,0],"to":[1e10,0,0]})").contains("needs from"));
    CHECK(room.error("navigation_set", R"({"value":{"cellSize":0}})").contains("cellSize"));
}

TEST_CASE("character_set replaces a capsule where it stands") {
    Room room;
    floorOf(room);
    const std::uint64_t id =
        spawned(room, R"({"name":"walker","components":{"Transform":{},"Character":{}}})");
    room.ok("sim_step", R"({"ticks":10})");
    room.ok("character_set", std::format(R"({{"id":{},"value":{{"halfHeight":1.2}}}})", id));
    const runtime::Entity walker = runtime::entityFromPacked(id);
    const auto state = room.world.characterState(walker);
    REQUIRE(state.has_value());
    CHECK(state.value_or(runtime::CharacterState{}).halfHeight == 1.2F);
    CHECK(state.value_or(runtime::CharacterState{}).ground == physics::GroundState::OnGround);
    // 2 * 1.2 + 2 * 0.3 m tall.
    CHECK(room.ok("query_overlap", R"({"center":[0,2.8,0],"half_extents":[0.1,0.1,0.1]})")
              .contains("walker"));
    CHECK_FALSE(room.ok("query_overlap", R"({"center":[0,3.2,0],"half_extents":[0.1,0.1,0.1]})")
                    .contains("walker"));
    CHECK(room.error("character_set", std::format(R"({{"id":{},"value":{{"radius":0}}}})", id))
              .contains("character needs"));
}

TEST_CASE("a joint names its entities by id or name and is placed in the world") {
    Room room;
    // A door turned by a quarter: its local -X points to +Z.
    const std::uint64_t door =
        spawned(room, R"({"name":"door","components":{"Transform":{"position":[5,1,0],)"
                      R"("rotation":[0,0.70710678,0,0.70710678]},)"
                      R"("RigidBody":{"halfExtents":[0.5,1,0.05]}}})");
    const std::uint64_t frame =
        spawned(room, R"({"name":"frame","components":{"Transform":{"position":[5,1,1]},)"
                      R"("RigidBody":{"motion":"Static","halfExtents":[0.1,1,0.1]}}})");
    const std::uint64_t hinge =
        spawned(room, R"({"name":"hinge","components":{"Joint":{"a":"door","b":"frame",)"
                      R"("kind":"Hinge","motor":"Velocity","motorTarget":1}},)"
                      R"("joint_frame":{"anchor":[5,1,0.5]}})");
    const runtime::Joint joint = jointOf(room, hinge);
    CHECK(joint.a == runtime::entityFromPacked(door));
    CHECK(joint.b == runtime::entityFromPacked(frame));
    CHECK(joint.anchorA.x == doctest::Approx(-0.5));
    CHECK(joint.anchorA.z == doctest::Approx(0.0));
    CHECK(joint.anchorB.z == doctest::Approx(-0.5));
    CHECK(joint.axisA.y == doctest::Approx(1.0F));
    room.ok("sim_step", R"({"ticks":60})");
    const runtime::Transform turned = room.transform(door);
    CHECK(turned.position.x < 4.9); // About one radian around the anchor.
    CHECK(turned.position.y == doctest::Approx(1.0).epsilon(0.01));

    // Entities are told by id, and a change keeps what it does not name.
    CHECK(room.ok("entity_get", std::format(R"({{"id":{}}})", hinge))
              .contains(std::format(R"("a":{},"b":{})", door, frame)));
    room.ok("joint_set", std::format(R"({{"id":{},"value":{{"motorTarget":0}}}})", hinge));
    CHECK(jointOf(room, hinge).b == joint.b);
    CHECK(jointOf(room, hinge).motor == runtime::JointMotor::Velocity);
    room.ok("joint_set",
            std::format(R"({{"id":{},"value":{{"b":0,"anchorB":[5,1,0.5]}}}})", hinge));
    CHECK_FALSE(jointOf(room, hinge).b.isValid());

    CHECK(room.error("joint_set", std::format(R"({{"id":{},"value":{{"a":"gate"}}}})", hinge))
              .contains("Joint.a: no entity named 'gate'"));
    spawned(room, R"({"name":"door","components":{}})");
    CHECK(room.error("joint_set", std::format(R"({{"id":{},"value":{{"a":"door"}}}})", hinge))
              .contains("several entities"));
    CHECK(room.error("entity_spawn",
                     R"({"components":{"Joint":{"a":"frame"}},"joint_frame":{"anchor":[0,0,0]}})")
              .contains("Dynamic"));
    CHECK(room.error("entity_spawn", R"({"components":{},"joint_frame":{"anchor":[0,0,0]}})")
              .contains("needs a Joint"));
    CHECK(room.error("entity_spawn",
                     std::format(R"({{"components":{{"Joint":{{"a":{}}}}},)"
                                 R"("joint_frame":{{"anchor":[0,0,0],"axis":[0,0,0]}}}})",
                                 door))
              .contains("non-zero axis"));
    CHECK(room.error("entity_spawn", std::format(R"({{"components":{{"Joint":{{"a":{}}}}},)"
                                                 R"("joint_frame":{{"anchor":[1e100,0,0]}}}})",
                                                 door))
              .contains("within 1e9 m"));

    // Single precision has steps of 8 mm at 100 km.
    const std::uint64_t far = spawned(room, R"({"name":"far","components":{"Transform":)"
                                            R"({"position":[100000,1,0]},"RigidBody":{}}})");
    const std::uint64_t pin =
        spawned(room, std::format(R"({{"components":{{"Joint":{{"a":{}}}}},)"
                                  R"("joint_frame":{{"anchor":[100000.003,1,0]}}}})",
                                  far));
    CHECK(jointOf(room, pin).anchorB.x == 100000.003);
    CHECK(jointOf(room, pin).anchorA.x == doctest::Approx(0.003));
}

} // namespace
} // namespace kagami::agent_mcp
