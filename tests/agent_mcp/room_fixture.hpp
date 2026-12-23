// SPDX-License-Identifier: Apache-2.0
#pragma once
// A World behind an MCP session without a renderer.
#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/json.hpp>

#include <doctest/doctest.h>

#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::agent_mcp {

/// A world with a static floor and three static crates, and no renderer.
struct Room {
    runtime::World world;
    runtime::AssetLibrary assets;
    Session session;

    explicit Room(Policy policy = {}, runtime::SimulationLibrary* collision = nullptr)
        : world(make(collision)), session({.world = &world, .assets = &assets}, std::move(policy)) {
    }

    static runtime::World make(runtime::SimulationLibrary* collision) {
        auto world = runtime::World::create(runtime::Registry{}, nullptr, collision);
        REQUIRE(world.has_value());
        return std::move(*world);
    }

    /// Calls a tool that must succeed and returns its result text.
    std::string ok(std::string_view tool, std::string_view arguments = "{}") {
        const ToolOutput out = session.callTool(tool, arguments);
        INFO(tool << " " << arguments << " -> " << out.json);
        REQUIRE_FALSE(out.isError);
        return out.json;
    }
    /// Calls a tool that must fail and returns its error text.
    std::string error(std::string_view tool, std::string_view arguments = "{}") {
        const ToolOutput out = session.callTool(tool, arguments);
        INFO(tool << " " << arguments << " -> " << out.json);
        REQUIRE(out.isError);
        return out.json;
    }
    std::uint64_t spawnBox(std::string_view name, double x, double y, double z, bool dynamic) {
        const auto text = ok(
            "entity_spawn",
            std::format(
                R"({{"name":"{}","components":{{"Transform":{{"position":[{},{},{}]}},"RigidBody":{{"motion":"{}","halfExtents":[0.5,0.5,0.5]}}}}}})",
                name, x, y, z, dynamic ? "Dynamic" : "Static"));
        return number(text, "id");
    }
    static std::uint64_t number(const std::string& json, const char* key) {
        const auto doc = json::read(json);
        REQUIRE(doc.has_value());
        return yyjson_get_uint(yyjson_obj_get(yyjson_doc_get_root(doc->get()), key));
    }
    [[nodiscard]] runtime::Transform transform(std::uint64_t id) const {
        const auto* t = world.registry().get<runtime::Transform>(runtime::entityFromPacked(id));
        REQUIRE(t != nullptr);
        return t != nullptr ? *t : runtime::Transform{};
    }
};

inline std::uint64_t floorOf(Room& room) {
    return Room::number(
        room.ok(
            "entity_spawn",
            R"({"name":"floor","components":{"Transform":{"position":[0,-0.5,0]},"RigidBody":{"motion":"Static","halfExtents":[20,0.5,20]}}})"),
        "id");
}

} // namespace kagami::agent_mcp
