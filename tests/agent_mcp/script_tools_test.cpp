// SPDX-License-Identifier: Apache-2.0
// Prefabs and messages over MCP (docs/gameplay.md §3, §4): scene_describe, prefab_spawn,
// script_send.
#include "collision_fixture.hpp"
#include "room_fixture.hpp"
#include "scratch_dir.hpp"

#include <format>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>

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

} // namespace kagami::agent_mcp
