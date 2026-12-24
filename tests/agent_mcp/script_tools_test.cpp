// SPDX-License-Identifier: Apache-2.0
// Prefabs, messages, levels, animation graphs, IK, cameras and sequences over MCP (docs/gameplay.md
// §3–§7):
// scene_describe, prefab_spawn, level_load, script_send, animate.
#include "collision_fixture.hpp"
#include "room_fixture.hpp"
#include "scratch_dir.hpp"

#include <format>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <utility>

namespace kagami::agent_mcp {

TEST_CASE("prefab_spawn creates a cooked prefab and script_send reaches its script") {
    const test::ScratchDir directory("prefabs");
    const auto library = test::CollisionAssets(directory.path()).open();
    Room room({}, library.get());
    auto assets = runtime::AssetLibrary::open(directory.path());
    REQUIRE(assets.has_value());
    room.assets = std::move(*assets);
    const std::string guid = toString(test::kCrates);
    CHECK(room.ok("scene_describe").contains(std::format(R"("guid":"{}")", guid)));

    const std::uint64_t first = Room::number(
        room.ok(
            "prefab_spawn",
            std::format(
                R"({{"prefab":"{}","position":[1,2,3],"rotation":[0,1,0,0],"name":"pair","state":[4]}})",
                guid)),
        "id");
    CHECK(room.world.registry().size() == 3);
    CHECK(room.transform(first).position == Vec3d{1.0, 2.0, 3.0});
    // The manifest name works too.
    room.ok("prefab_spawn", std::format(R"({{"prefab":"{}.bin"}})", guid));
    CHECK(room.error("prefab_spawn", R"({"prefab":"nothing"})").contains("scene_describe"));
    CHECK(room.error("prefab_spawn", std::format(R"({{"prefab":"{}","state":["a"]}})", guid))
              .contains("state"));

    CHECK(room.error("script_send", R"({"id":"pair","name":"go"})").contains("Script"));
    room.ok(
        "script_load",
        R"({"name":"count","source":"function event(self, event) kagami.set(self, 'ScriptState', { values = { event.value, 0, 0, 0, 0, 0, 0, 0 } }) end"})");
    const std::uint64_t counter = Room::number(
        room.ok("entity_spawn",
                R"({"name":"counter","components":{"Script":{"name":"count"},"ScriptState":{}}})"),
        "id");
    room.ok("script_send", R"({"id":"counter","name":"go","value":3,"delay":0.05})");
    const auto value = [&] {
        return room.world.registry()
            .get<runtime::ScriptState>(runtime::entityFromPacked(counter))
            ->values[0];
    };
    room.ok("sim_step", R"({"ticks":3})");
    CHECK(value() == 0.0);
    room.ok("sim_step", R"({"ticks":1})");
    CHECK(value() == 3.0);
    CHECK(
        room.error("script_send", R"({"id":"counter","name":"go","delay":1e9})").contains("3600"));
}

TEST_CASE("level_load replaces the world but for what it keeps") {
    const test::ScratchDir directory("level");
    const auto library = test::CollisionAssets(directory.path()).open();
    Room room({}, library.get());
    auto assets = runtime::AssetLibrary::open(directory.path());
    REQUIRE(assets.has_value());
    room.assets = std::move(*assets);
    room.ok("entity_spawn", R"({"name":"player","components":{"Persistent":{"key":7}}})");
    room.ok("entity_spawn", R"({"name":"old","components":{}})");
    const std::string guid = toString(test::kCrates);

    CHECK(room.error("level_load", R"({"scene":"nothing"})").contains("scene_describe"));
    CHECK(room.error("level_load", std::format(R"({{"scene":"{}","keep":["nobody"]}})", guid))
              .contains("nobody"));
    room.ok("txn_begin");
    room.ok("level_load", std::format(R"({{"scene":"{}"}})", guid));
    CHECK(room.world.registry().size() == 3);
    room.ok("txn_rollback");
    CHECK(room.world.registry().size() == 2);

    const std::uint64_t first = Room::number(
        room.ok("level_load", std::format(R"({{"scene":"{}","keep":["player"]}})", guid)), "id");
    CHECK(room.world.registry().size() == 4);
    CHECK(room.transform(first).position == Vec3d{});
    CHECK(room.world.registry().resource<runtime::Level>().scene == test::kCrates);
    const std::string scene = room.ok("scene_describe");
    CHECK(scene.contains("player"));
    CHECK_FALSE(scene.contains(R"("old")"));
}

TEST_CASE("animate drives an animation graph by name") {
    const test::ScratchDir directory("animate");
    const auto library = test::CollisionAssets(directory.path()).open();
    Room room({}, library.get());
    auto assets = runtime::AssetLibrary::open(directory.path());
    REQUIRE(assets.has_value());
    room.assets = std::move(*assets);
    const std::string graph = toString(test::kLocomotion);
    CHECK(room.ok("scene_describe").contains(std::format(R"("graphs":[{{"name":"{}.bin")", graph)));
    const std::uint64_t id = Room::number(
        room.ok("entity_spawn", std::format(R"({{"name":"hero","components":{{"AnimationGraph":)"
                                            R"({{"graph":"{}","rootMotion":1}}}}}})",
                                            graph)),
        "id");
    const auto component = [&] -> const runtime::AnimationGraph& {
        return *room.world.registry().get<runtime::AnimationGraph>(runtime::entityFromPacked(id));
    };

    room.ok("animate", R"({"id":"hero","parameters":{"speed":2.5}})");
    CHECK(component().parameters[0] == 2.5F);
    CHECK(component().rootMotion == 1);
    room.ok("animate", R"({"id":"hero","state":"Hit","root_motion":false})");
    CHECK(component().rootMotion == 0);
    CHECK(room.ok("entity_get", std::format(R"({{"id":{}}})", id))
              .contains(R"("animation_state":"Hit")"));
    // Without a model, a state lasts 1 s; the end of this one leads back.
    room.ok("sim_step", R"({"ticks":70})");
    CHECK(room.ok("entity_get", std::format(R"({{"id":{}}})", id))
              .contains(R"("animation_state":"Move")"));

    // An error changes nothing and says what exists.
    CHECK(room.error("animate", R"({"id":"hero","parameters":{"speed":1,"sped":1}})")
              .contains("speed, angry"));
    CHECK(component().parameters[0] == 2.5F);
    CHECK(room.error("animate", R"({"id":"hero","state":"Fly"})").contains("Move, Hit, Turn"));
    CHECK(room.error("animate", R"({"id":"hero","graph":"none"})").contains("scene_describe"));

    room.ok("entity_spawn", R"({"name":"extra","components":{}})");
    CHECK(room.error("animate", R"({"id":"extra","state":"Hit"})").contains("no AnimationGraph"));
    room.ok("animate", std::format(R"({{"id":"extra","graph":"{}","state":"Turn"}})", graph));
}

TEST_CASE("IK components are set by name") {
    Room room;
    const std::uint64_t hero = Room::number(
        room.ok("entity_spawn", R"({"name":"hero","components":{"FootIk":{"reach":0.3}}})"), "id");
    const std::uint64_t id = Room::number(
        room.ok("entity_spawn",
                R"({"name":"cup","components":{"IkTarget":{"model":"hero","chain":"handR"}}})"),
        "id");
    const auto set = [](std::uint64_t entity, std::string_view value) {
        return std::format(R"({{"id":{},"value":{}}})", entity, value);
    };
    room.ok("ik_target_set", set(id, R"({"weight":0.5})"));
    room.ok("foot_ik_set", set(hero, R"({"weight":0.25})"));
    const runtime::Registry& registry = room.world.registry();
    const auto* target = registry.get<runtime::IkTarget>(runtime::entityFromPacked(id));
    REQUIRE(target != nullptr);
    CHECK(runtime::nameOf(registry, target->model) == "hero");
    CHECK(std::string_view(target->chain.data()) == "handR");
    CHECK(target->weight == 0.5F);
    const auto* feet = registry.get<runtime::FootIk>(target->model);
    REQUIRE(feet != nullptr);
    CHECK(feet->reach == 0.3F);
    CHECK(feet->weight == 0.25F);
    CHECK(room.error("ik_target_set", set(id, R"({"model":"ghost"})")).contains("IkTarget.model"));
    room.ok("ik_target_set", set(id, R"({"model":0})"));
    CHECK_FALSE(registry.get<runtime::IkTarget>(runtime::entityFromPacked(id))->model.isValid());
}

TEST_CASE("camera components are set by name") {
    Room room;
    room.ok("entity_spawn", R"({"name":"hero","components":{"Transform":{"position":[2,0,0]}}})");
    const std::uint64_t id =
        Room::number(room.ok("entity_spawn", R"({"components":{"VirtualCamera":{"verticalFov":0.7},
            "CameraRig":{"target":"hero","kind":"Orbit","lookOffset":[0,0,0],"pitch":0}}})"),
                     "id");
    room.ok("camera_rig_set", std::format(R"({{"id":{},"value":{{"distance":3}}}})", id));
    room.ok("virtual_camera_set", std::format(R"({{"id":{},"value":{{"ev100":2}}}})", id));
    room.world.tick();
    const runtime::Camera& camera = room.world.camera();
    CHECK(camera.position.x == doctest::Approx(2.0));
    CHECK(camera.position.z == doctest::Approx(3.0));
    CHECK(camera.verticalFov == 0.7F);
    CHECK(camera.ev100 == 2.0F);
    CHECK(room.error("camera_rig_set", std::format(R"({{"id":{0},"value":{{"target":{0}}}}})", id))
              .contains("its own entity"));
}

TEST_CASE("a sequence is listed, held at a time and checked") {
    const test::ScratchDir directory("sequence-tools");
    const auto library = test::CollisionAssets(directory.path()).open();
    Room room({}, library.get());
    auto assets = runtime::AssetLibrary::open(directory.path());
    REQUIRE(assets.has_value());
    room.assets = std::move(*assets);
    const std::string guid = toString(test::kReel);
    CHECK(
        room.ok("scene_describe").contains(std::format(R"("sequences":[{{"name":"{}.bin")", guid)));
    room.ok("entity_spawn", R"({"name":"still","components":{"Transform":{},"VirtualCamera":{}}})");
    const std::uint64_t id = Room::number(
        room.ok("entity_spawn",
                std::format(R"({{"components":{{"Sequence":{{"asset":"{}"}}}}}})", guid)),
        "id");
    room.ok("sequence_set", std::format(R"({{"id":{},"value":{{"time":1,"speed":0}}}})", id));
    room.ok("sim_step", R"({"ticks":2})");
    CHECK(room.world.camera().position == Vec3d{0.0, 3.0, 9.0});
    CHECK(room.ok("script_errors").contains("follower"));
    CHECK(room.error("sequence_set", std::format(R"({{"id":{},"value":{{"asset":"{}"}}}})", id,
                                                 toString(test::kCrates)))
              .contains(toString(test::kCrates)));
}

} // namespace kagami::agent_mcp
