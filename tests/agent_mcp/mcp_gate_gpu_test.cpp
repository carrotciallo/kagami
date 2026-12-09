// SPDX-License-Identifier: Apache-2.0
// Phase 6 automated gate (docs/roadmap.md): a scripted, deterministic MCP session builds a
// multi-object scene with the physics-validated layout tools, finds an over-exposed light from
// p99 telemetry and fixes it, and rolls back a transaction holding a rejected edit, with no
// manual step.
#include "mcp_fixtures.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <format>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <vector>

namespace kagami::test {
namespace {

constexpr std::uint32_t kWidth = 320;
constexpr std::uint32_t kHeight = 180;

std::uint64_t spawnCrate(McpRoom& room, std::string_view asset) {
    return static_cast<std::uint64_t>(
        room.call(
                "entity_spawn",
                std::format(
                    R"({{"name":"crate","asset":"{}","components":{{"Transform":{{"position":[0,2,0]}},"RigidBody":{{"motion":"Static","halfExtents":[0.15,0.15,0.15]}}}}}})",
                    asset))
            .number("id"));
}

/// The id and intensity of the brightest rect light, as an agent reads them from
/// scene_describe.
std::pair<std::uint64_t, double> brightestRectLight(McpRoom& room) {
    const ToolJson scene = room.call("scene_describe");
    std::pair<std::uint64_t, double> brightest{0, -1.0};
    yyjson_val const* entity = nullptr;
    yyjson_arr_iter iter = yyjson_arr_iter_with(scene.get("entities"));
    while ((entity = yyjson_arr_iter_next(&iter)) != nullptr) {
        yyjson_val const* light = yyjson_obj_get(yyjson_obj_get(entity, "components"), "Light");
        if (light == nullptr ||
            std::string_view(yyjson_get_str(yyjson_obj_get(light, "kind"))) != "Rect") {
            continue;
        }
        const double intensity = yyjson_get_num(yyjson_obj_get(light, "intensity"));
        if (intensity > brightest.second) {
            brightest = {yyjson_get_uint(yyjson_obj_get(entity, "id")), intensity};
        }
    }
    return brightest;
}

TEST_CASE("Phase 6 gate: layout, over-exposure fix and rollback of a rejected edit") {
    McpRoom room;
    room.call("view_capture", std::format(R"({{"width":{},"height":{}}})", kWidth, kHeight));

    // 1. Build: a floor slab and four crates placed by the layout tools, in one transaction.
    room.call("txn_begin");
    room.call(
        "entity_spawn",
        R"({"name":"floor","components":{"Transform":{"position":[0,-0.05,0]},"RigidBody":{"motion":"Static","halfExtents":[3,0.05,4]}}})");
    const std::array<std::uint64_t, 3> row{spawnCrate(room, "Avocado"), spawnCrate(room, "BoomBox"),
                                           spawnCrate(room, "WaterBottle")};
    const std::uint64_t beside = spawnCrate(room, "Avocado");
    room.call("layout_row",
              std::format(R"({{"ids":[{},{},{}],"start":[-1,-1],"direction":[1,0],"spacing":0.6}})",
                          row[0], row[1], row[2]));
    room.call("layout_next_to",
              std::format(R"({{"id":{},"anchor":{},"side":"+z","gap":0.1}})", beside, row[0]));
    const ToolJson committed = room.call("txn_commit");
    for (const std::uint64_t id : {row[0], row[1], row[2], beside}) {
        const runtime::Entity entity = runtime::entityFromPacked(id);
        const auto* transform = room.world.registry().get<runtime::Transform>(entity);
        REQUIRE(transform != nullptr);
        CHECK(transform->position.y == doctest::Approx(0.151).epsilon(1e-3)); // On the floor.
        CHECK(room.world.overlaps(entity, 0.005F).empty());
    }
    const runtime::Transform& anchor =
        *room.world.registry().get<runtime::Transform>(runtime::entityFromPacked(row[0]));
    CHECK(room.world.registry()
              .get<runtime::Transform>(runtime::entityFromPacked(beside))
              ->position.z == doctest::Approx(anchor.position.z + 0.4).epsilon(1e-3));
    const auto transaction = static_cast<std::uint64_t>(committed.number("transaction"));
    const std::size_t built = room.world.journal().size();
    CHECK(room.world.journal().back().transaction == transaction);

    // 2. A light is over-driven; the agent sees it in p99 telemetry, finds it and fixes it.
    const auto [panel, nominal] = brightestRectLight(room);
    REQUIRE(nominal > 0.0);
    room.call("light_set", std::format(R"({{"id":{},"value":{{"intensity":1e6}}}})", panel));
    room.call("camera_look_at", R"({"position":[-1.2,1.3,0.5],"target":[-1.2,3.0,0.5001]})");
    const ToolJson hot = room.call("view_capture", R"({"accumulate_frames":4})");
    REQUIRE(yyjson_get_bool(hot.get("overdriven")));
    const auto [culprit, intensity] = brightestRectLight(room);
    CHECK(culprit == panel);
    room.call("light_set",
              std::format(R"({{"id":{},"value":{{"intensity":{}}}}})", culprit, intensity * 1e-3));
    const ToolJson fixed = room.call("view_capture", R"({"accumulate_frames":4})");
    CHECK_FALSE(yyjson_get_bool(fixed.get("overdriven")));
    CHECK(fixed.number("p99_relative") <= 32.0);

    // 3. A transaction with a valid edit and a rejected one is rolled back exactly.
    const std::uint64_t before = room.world.stateHash();
    const std::size_t journaled = room.world.journal().size();
    room.call("txn_begin");
    room.call("transform_set",
              std::format(R"({{"id":{},"value":{{"position":[2,0.151,2]}}}})", row[1]));
    room.reject("layout_place_on", std::format(R"({{"id":{},"at":[100,100]}})", row[2]));
    room.reject("light_set", std::format(R"({{"id":{},"value":{{"intensity":-1}}}})", panel));
    room.call("txn_rollback");
    CHECK(room.world.stateHash() == before);
    CHECK(room.world.journal().size() == journaled);
    CHECK(journaled == built + 3); // Two light edits and one camera edit.
}

} // namespace
} // namespace kagami::test
