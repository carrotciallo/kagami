// SPDX-License-Identifier: Apache-2.0
// MCP tools without a GPU: capability scoping, input hardening, budgets, generated struct
// tools, physics-validated layout and geometric queries (Charter §21, docs/mcp.md).
#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/json.hpp>

#include <doctest/doctest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::agent_mcp {
namespace {

/// A world with a static floor and three static crates, and no renderer.
struct Room {
    runtime::World world;
    runtime::AssetLibrary assets;
    Session session;

    explicit Room(Policy policy = {})
        : world(make()), session({.world = &world, .assets = &assets}, std::move(policy)) {}

    static runtime::World make() {
        auto world = runtime::World::create(runtime::Registry{});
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

std::uint64_t floorOf(Room& room) {
    return Room::number(
        room.ok("entity_spawn",
                R"({"name":"floor","components":{"Transform":{"position":[0,-0.5,0]},"RigidBody":{"motion":"Static","halfExtents":[20,0.5,20]}}})"),
        "id");
}

TEST_CASE("capabilities scope both tools/list and tools/call") {
    Room readOnly(Policy{.sceneEdit = false});
    const std::string list = readOnly.session.toolsJson();
    CHECK(list.contains("\"scene_describe\""));
    CHECK_FALSE(list.contains("\"entity_spawn\""));
    CHECK_FALSE(list.contains("\"scene_save\""));
    CHECK(readOnly.error("txn_begin").contains("scene edit capability"));
    CHECK(readOnly.error("scene_save", R"({"path":"/tmp/kagami-x/a.json"})")
              .contains("asset write capability"));
    readOnly.ok("scene_describe");
    readOnly.ok("query_overlap", R"({"center":[0,0,0],"half_extents":[1,1,1]})");
}

TEST_CASE("generated struct tools merge the given fields over the current value") {
    Room room;
    const std::uint64_t id = room.spawnBox("crate", 0.0, 3.0, 0.0, false);
    room.ok("transform_set", std::format(R"({{"id":{},"value":{{"position":[1,2,3]}}}})", id));
    const runtime::Transform t = room.transform(id);
    CHECK(t.position.x == doctest::Approx(1.0));
    CHECK(t.position.z == doctest::Approx(3.0));
    CHECK(t.scale.x == doctest::Approx(1.0F)); // untouched field kept
    CHECK(room.error("transform_set", std::format(R"({{"id":{},"value":{{"bogus":1}}}})", id))
              .contains("no such field"));
    CHECK(room.error("light_set", std::format(R"({{"id":{},"value":{{"intensity":5}}}})", id))
              .contains("Light"));
    room.ok("camera_set", R"({"value":{"ev100":3.5}})");
    CHECK(room.world.camera().ev100 == doctest::Approx(3.5F));
    CHECK(room.session.toolsJson().contains("\"halfExtents\"")); // generated RigidBody schema
}

TEST_CASE("tool input that looks like shell syntax or escapes the sandbox is rejected") {
    const std::filesystem::path sandbox = "/tmp/kagami-mcp-tools-test";
    std::filesystem::create_directories(sandbox / "scenes");
    Room room(Policy{.assetWrite = true, .projectRoot = sandbox});
    // JSON string literals.
    for (const std::string_view name :
         {R"j("a;rm -rf /")j", R"j("$(id)")j", R"j("`id`")j", R"j("a|b")j", R"j("x > y")j",
          R"j("a\nb")j"}) {
        CAPTURE(name);
        CHECK(room.error("entity_spawn", std::format(R"({{"name":{},"components":{{}}}})", name))
                  .contains("argument text"));
    }
    for (const std::string_view path :
         {"/etc/passwd.json", "../escape.json", "scenes/../../x.json", "/tmp/other/a.json",
          "/tmp/kagami-mcp-tools-test/missing/a.json", "scenes/a.txt", "scenes/a b.json",
          "/tmp/kagami-mcp-tools-test/../kagami-mcp-tools-test/a.json"}) {
        CAPTURE(path);
        CHECK(room.error("scene_save", std::format(R"({{"path":"{}"}})", path))
                  .contains("rejected"));
    }
#ifndef _WIN32 // Windows symbolic links need a privilege (and Wine has none).
    // A symbolic link inside the sandbox may not lead out of it.
    std::filesystem::remove(sandbox / "link");
    std::filesystem::create_directory_symlink("/tmp", sandbox / "link");
    CHECK(room.error("scene_save", R"({"path":"link/out.json"})").contains("outside"));
#endif
    room.ok("scene_save", R"({"path":"scenes/room.json"})");
    room.ok("scene_save", R"({"path":"/tmp/kagami-mcp-tools-test/scenes/abs.json"})");
    CHECK(std::filesystem::file_size(sandbox / "scenes/room.json") > 0);
    std::filesystem::remove_all(sandbox);
}

TEST_CASE("messages and transactions are bounded") {
    Room room(Policy{.maxTransactionCommands = 3, .maxMessageBytes = 512});
    const std::string big(600, 'x');
    CHECK(room.session.handle(big).value_or("").contains("exceeds 512 bytes"));
    CHECK(room.error("entity_spawn", std::format(R"({{"name":"{}","components":{{}}}})", big))
              .contains("exceed"));

    const std::uint64_t id = room.spawnBox("crate", 0.0, 3.0, 0.0, false);
    room.ok("txn_begin");
    for (int i = 0; i < 3; ++i) {
        room.ok("transform_set",
                std::format(R"({{"id":{},"value":{{"position":[{},3,0]}}}})", id, i));
    }
    CHECK(room.error("transform_set", std::format(R"({{"id":{},"value":{{"position":[9,3,0]}}}})",
                                                  id))
              .contains("budget"));
    const std::string committed = room.ok("txn_commit");
    // The spawn outside the transaction was transaction 1; the three edits share id 2.
    CHECK(Room::number(committed, "transaction") == 2);
    const auto& journal = room.world.journal();
    REQUIRE(journal.size() == 4);
    CHECK(journal[0].transaction == 1);
    CHECK(journal[3].transaction == 2);

    Room slow(Policy{.maxTransactionTime = std::chrono::seconds{-1}});
    slow.ok("txn_begin");
    CHECK(slow.error("entity_spawn", R"({"components":{}})").contains("time budget"));
    CHECK(slow.error("txn_commit").contains("time budget"));
    slow.ok("txn_rollback");
}

TEST_CASE("layout primitives rest entities on supports and refuse interpenetration") {
    Room room;
    const std::uint64_t floor = floorOf(room);
    const std::uint64_t a = room.spawnBox("a", 0.0, 5.0, 0.0, false);
    const std::uint64_t b = room.spawnBox("b", 4.0, 7.0, 0.0, false);
    const std::uint64_t c = room.spawnBox("c", 8.0, 9.0, 0.0, false);

    room.ok("layout_place_on", std::format(R"({{"id":{}}})", a));
    CHECK(room.transform(a).position.y == doctest::Approx(0.501).epsilon(1e-4));

    // Stack b on a, then put c beside a.
    room.ok("layout_place_on", std::format(R"({{"id":{},"at":[0,0]}})", b));
    CHECK(room.transform(b).position.y == doctest::Approx(1.502).epsilon(1e-4));
    room.ok("layout_next_to", std::format(R"({{"id":{},"anchor":{},"side":"+x","gap":0.25}})", c, a));
    CHECK(room.transform(c).position.x == doctest::Approx(1.25).epsilon(1e-4));
    CHECK(room.transform(c).position.y == doctest::Approx(0.501).epsilon(1e-4));

    // Raycast and overlap queries see the result.
    const std::string hit = room.ok("query_raycast", R"({"origin":[0,10,0],"direction":[0,-1,0]})");
    CHECK(Room::number(hit, "id") == b);
    const std::string over = room.ok("query_overlap", R"({"center":[0,0,0],"half_extents":[0.4,0.4,0.4]})");
    CHECK(over.contains(std::format("\"id\":{}", a)));
    CHECK(over.contains(std::format("\"id\":{}", floor)));

    // A row narrower than the crates is refused before anything moves.
    CHECK(room.error("layout_row",
                     std::format(R"({{"ids":[{},{}],"start":[-5,5],"direction":[1,0],"spacing":0.5}})",
                                 a, c))
              .contains("spacing"));
    // A pillar beside c's slot: a is placed, c would penetrate the pillar, so a moves back too.
    room.ok("entity_spawn",
            R"({"name":"pillar","components":{"Transform":{"position":[-2.2,3,5]},"RigidBody":{"motion":"Static","halfExtents":[0.5,3,0.5]}}})");
    const runtime::Transform before = room.transform(a);
    CHECK(room.error("layout_row",
                     std::format(R"({{"ids":[{},{}],"start":[-5,5],"direction":[1,0],"spacing":2}})",
                                 a, c))
              .contains("penetrate"));
    CHECK(room.transform(a).position.x == doctest::Approx(before.position.x));
    CHECK_FALSE(room.world.transactionOpen());
    room.ok("layout_row",
            std::format(R"({{"ids":[{},{}],"start":[-5,-8],"direction":[1,0],"spacing":2}})", a, c));
    CHECK(room.transform(c).position.x == doctest::Approx(-3.0));
    CHECK(room.transform(c).position.y == doctest::Approx(0.501).epsilon(1e-4));
    CHECK(room.error("layout_place_on", std::format(R"({{"id":{},"at":[100,100]}})", a))
              .contains("no surface"));
}

TEST_CASE("scripts load over MCP, run each tick and report their failures") {
    Room room;
    // Program text may hold newlines and comparison operators; its name may not hold shell text.
    room.ok("script_load", R"({"name":"rise","source":"function tick(self)\n  local t = kagami.get(self, 'Transform')\n  if t.position[2] < 10 then\n    kagami.set(self, 'Transform', { position = { 0, t.position[2] + 1, 0 } })\n  end\nend"})");
    CHECK(room.error("script_load", R"({"name":"a;b","source":"function tick() end"})")
              .contains("argument text"));
    CHECK(room.error("script_load", R"({"name":"broken","source":"function tick( end"})")
              .contains("does not compile"));
    room.ok("script_load", R"({"name":"boom","source":"function tick(self) error('boom') end"})");
    const std::uint64_t riser = Room::number(
        room.ok("entity_spawn",
                R"({"name":"riser","components":{"Script":{"name":"rise"},"ScriptState":{}}})"),
        "id");
    room.ok("entity_spawn", R"({"name":"bomb","components":{"Script":{"name":"boom"}}})");
    room.world.tick();
    room.world.tick();
    CHECK(room.transform(riser).position.y == doctest::Approx(2.0));
    const std::string errors = room.ok("script_errors");
    CHECK(errors.contains("boom"));
    CHECK(room.world.scriptErrors().size() == 2);
    Room readOnly(Policy{.sceneEdit = false});
    CHECK(readOnly.error("script_load", R"({"name":"x","source":""})")
              .contains("scene edit capability"));
}

} // namespace
} // namespace kagami::agent_mcp
