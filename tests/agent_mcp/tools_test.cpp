// SPDX-License-Identifier: Apache-2.0
// MCP tools without a GPU: capability scoping, input hardening, budgets, generated struct
// tools, physics-validated layout and geometric queries (Charter §21, docs/mcp.md).
#include "collision_fixture.hpp"
#include "room_fixture.hpp"
#include "scratch_dir.hpp"

#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/json.hpp>

#include <doctest/doctest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <numbers>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <utility>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace kagami::agent_mcp {
namespace {

TEST_CASE("capabilities scope both tools/list and tools/call") {
    Room readOnly(Policy{.sceneEdit = false});
    const std::string list = readOnly.session.toolsJson();
    CHECK(list.contains("\"scene_describe\""));
    CHECK_FALSE(list.contains("\"entity_spawn\""));
    CHECK_FALSE(list.contains("\"scene_save\""));
    CHECK_FALSE(list.contains("\"sim_step\""));
    CHECK(readOnly.error("sim_step", R"({"ticks":1})").contains("scene edit capability"));
    CHECK(readOnly.world.tickIndex() == 0);
    CHECK(readOnly.error("txn_begin").contains("scene edit capability"));
    CHECK(readOnly.error("scene_save", R"({"path":"/tmp/kagami-x/a.json"})")
              .contains("asset write capability"));
    readOnly.ok("scene_describe");
    readOnly.ok("query_overlap", R"({"center":[0,0,0],"half_extents":[1,1,1]})");
}

TEST_CASE("scene_describe reports surface luminance only for lights with a transform") {
    using runtime::LightKind;
    struct Case {
        runtime::Light light;
        double nits = 0.0; // Zero denotes a delta light with no surface.
    };
    constexpr float kAngle = std::numbers::pi_v<float> / 6; // sin(kAngle) = 1/2
    constexpr std::array<Case, 7> kCases{{
        {{.kind = LightKind::Rect, .intensity = 120}, 120},
        {{.kind = LightKind::Spot, .intensity = 30, .radius = 0.5F}, 120 / std::numbers::pi},
        {{.kind = LightKind::Spot, .intensity = 30}, 0},
        {{.kind = LightKind::Directional, .intensity = 60, .angularRadius = kAngle},
         240 / std::numbers::pi},
        {{.kind = LightKind::Directional, .intensity = 60}, 0},
        {{.kind = LightKind::Sun, .intensity = 90, .angularRadius = kAngle},
         360 / std::numbers::pi},
        {{.kind = LightKind::Sun, .intensity = 90}, 0},
    }};
    for (const auto& [light, nits] : kCases) {
        CAPTURE(light.intensity);
        CAPTURE(nits);
        Room room;
        runtime::Registry scene;
        const auto orphan = scene.create();
        scene.set(orphan, runtime::Light{.kind = LightKind::Rect, .intensity = 500});
        const auto lamp = scene.create();
        scene.set(lamp, runtime::Transform{});
        scene.set(lamp, light);
        auto world = runtime::World::create(std::move(scene));
        REQUIRE(world.has_value());
        room.world = std::move(*world);
        room.ok("camera_set", R"({"value":{"ev100":3}})");
        const auto doc = json::read(room.ok("scene_describe"));
        REQUIRE(doc.has_value());
        const auto* root = yyjson_doc_get_root(doc->get());
        CHECK(yyjson_arr_size(yyjson_obj_get(root, "entities")) == 2);
        const auto* sources = yyjson_obj_get(root, "light_sources");
        REQUIRE(yyjson_is_arr(sources));
        if (nits == 0) {
            CHECK(yyjson_arr_size(sources) == 0);
            continue;
        }
        REQUIRE(yyjson_arr_size(sources) == 1);
        const auto* source = yyjson_arr_get(sources, 0);
        CHECK(yyjson_get_uint(yyjson_obj_get(source, "entity")) == lamp.packed());
        CHECK(yyjson_get_num(yyjson_obj_get(source, "luminance_nits")) == doctest::Approx(nits));
        CHECK(yyjson_get_num(yyjson_obj_get(source, "luminance_relative")) ==
              doctest::Approx(nits / (1.2 * 8)));
    }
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
    const std::uint64_t lamp = Room::number(
        room.ok(
            "entity_spawn",
            R"({"name":"lamp","components":{"Transform":{},"Light":{"kind":"Spot","intensity":100}}})"),
        "id");
    room.ok("light_set", std::format(R"({{"id":{},"value":{{"radius":0.2}}}})", lamp));
    const auto* light = room.world.registry().get<runtime::Light>(runtime::entityFromPacked(lamp));
    REQUIRE(light != nullptr);
    CHECK(light->radius == doctest::Approx(0.2F));
    CHECK(light->intensity == doctest::Approx(100.0F));
    CHECK(room.error("light_set", std::format(R"({{"id":{},"value":{{"radius":-1}}}})", lamp))
              .contains("radius"));
    // At most one sun (docs/rendering.md §3.4), with a disk of angularRadius.
    const std::uint64_t sun = Room::number(
        room.ok(
            "entity_spawn",
            R"({"name":"sun","components":{"Transform":{},"Light":{"kind":"Sun","intensity":1e5,"angularRadius":0.004654}}})"),
        "id");
    CHECK(
        room.world.registry().get<runtime::Light>(runtime::entityFromPacked(sun))->angularRadius ==
        doctest::Approx(0.004654F));
    CHECK(room.error("light_set", std::format(R"({{"id":{},"value":{{"kind":"Sun"}}}})", lamp))
              .contains("Sun"));
    CHECK(room.error("light_set", std::format(R"({{"id":{},"value":{{"angularRadius":-1}}}})", sun))
              .contains("angularRadius"));
    room.ok("camera_set", R"({"value":{"ev100":3.5}})");
    CHECK(room.world.camera().ev100 == doctest::Approx(3.5F));
    CHECK(room.session.toolsJson().contains("\"halfExtents\"")); // generated RigidBody schema
}

TEST_CASE("tool text may hold shell metacharacters; only real input limits reject") {
    // No tool passes argument text to a shell, so shell syntax is ordinary text now (docs/mcp.md
    // §4). What still rejects is what the boundary actually cannot store or what escapes the
    // sandbox: over-long names, embedded NUL, illegal script names and paths outside the root.
    const kagami::test::ScratchDir scratch("mcp-tools-test", "/tmp");
    const std::filesystem::path& sandbox = scratch.path();
    std::filesystem::create_directories(sandbox / "scenes");
    Room room(Policy{.assetWrite = true, .projectRoot = sandbox});
    for (const std::string_view name : {R"j("a;rm -rf /")j", R"j("$(id)")j", R"j("`id`")j",
                                        R"j("a|b")j", R"j("x > y")j", R"j("back\\slash")j"}) {
        CAPTURE(name);
        room.ok("entity_spawn", std::format(R"({{"name":{},"components":{{}}}})", name));
    }
    // A newline is a legal JSON escape and a legal name byte; it used to be rejected as a control
    // character. Names are NUL-padded, so an embedded NUL must fail instead of truncating.
    room.ok("entity_spawn", R"j({"name":"a\nb","components":{}})j");
    CHECK(room.error("entity_spawn", R"j({"name":"a\u0000b","components":{}})j").contains("NUL"));
    // 63 bytes is the limit; 64 is not.
    room.ok("entity_spawn",
            std::format(R"({{"name":"{}","components":{{}}}})", std::string(63, 'x')));
    CHECK(room.error("entity_spawn",
                     std::format(R"({{"name":"{}","components":{{}}}})", std::string(64, 'x')))
              .contains("63 bytes"));
    // Script names keep their own pattern.
    CHECK(room.error("script_load", R"({"name":"bad name","source":""})").contains("script"));
    // Luau source is ordinary text: it holds newlines, semicolons and comparisons.
    room.ok(
        "script_load",
        R"j({"name":"ok","source":"function tick(self) local x = 1; if x < 2 then x = x + 1 end end"})j");
    // A path that stays inside the root is still writable; the sandbox tests live in their own
    // case below.
    room.ok("scene_save", R"({"path":"scenes/room.json"})");
    CHECK(std::filesystem::file_size(sandbox / "scenes/room.json") > 0);
}

TEST_CASE("paths outside the sandbox are rejected") {
    const kagami::test::ScratchDir scratch("mcp-tools-test", "/tmp");
    const std::filesystem::path& sandbox = scratch.path();
    const std::string root = sandbox.generic_string();
    const std::string leaf = sandbox.filename().generic_string();
    std::filesystem::create_directories(sandbox / "scenes");
    Room room(Policy{.assetWrite = true, .projectRoot = sandbox});
    for (const std::string& path :
         {std::string("/etc/passwd.json"), std::string("../escape.json"),
          std::string("scenes/../../x.json"), std::string("/tmp/other/a.json"),
          root + "/missing/a.json", std::string("scenes/a.txt"), std::string("scenes/a b.json"),
          std::format("{}/../{}/a.json", root, leaf)}) {
        CAPTURE(path);
        CHECK(
            room.error("scene_save", std::format(R"({{"path":"{}"}})", path)).contains("rejected"));
    }
    // A relative path resolves against the project root, an absolute one must sit under
    // /tmp/kagami-<name>/.
    room.ok("scene_save", R"({"path":"scenes/room.json"})");
    room.ok("scene_save", std::format(R"({{"path":"{}/scenes/abs.json"}})", root));
    CHECK(std::filesystem::file_size(sandbox / "scenes/room.json") > 0);
#ifndef _WIN32 // Windows symbolic links need a privilege (and Wine has none).
    // A symbolic link inside the sandbox may not lead out of it.
    std::filesystem::remove(sandbox / "link");
    std::filesystem::create_directory_symlink("/tmp", sandbox / "link");
    CHECK(room.error("scene_save", R"({"path":"link/out.json"})").contains("outside"));
    // A /tmp/kagami-* root that is itself a link out of /tmp, a link or FIFO at the target, and
    // a file directly in /tmp are refused.
    const std::filesystem::path outside = sandbox / "outside";
    const std::filesystem::path evil = root + "-evil"; // Derived from the owned name.
    std::filesystem::create_directories(outside);
    std::filesystem::create_directory_symlink(outside, evil);
    CHECK(room.error("scene_save", std::format(R"({{"path":"{}-evil/a.json"}})", root))
              .contains("root is not a directory"));
    std::filesystem::remove(evil);
    CHECK(room.error("scene_save", std::format(R"({{"path":"{}.json"}})", root))
              .contains("inside a /tmp/kagami-* directory"));
    std::filesystem::create_symlink(outside / "target.json", sandbox / "scenes/link.json");
    CHECK(room.error("scene_save", R"({"path":"scenes/link.json"})").contains("not a regular"));
    REQUIRE(::mkfifo((sandbox / "scenes/fifo.json").c_str(), 0600) == 0);
    CHECK(room.error("scene_save", R"({"path":"scenes/fifo.json"})").contains("not a regular"));
    CHECK_FALSE(std::filesystem::exists(outside / "target.json"));
#endif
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
    CHECK(room.error("transform_set",
                     std::format(R"({{"id":{},"value":{{"position":[9,3,0]}}}})", id))
              .contains("budget"));
    const std::string committed = room.ok("txn_commit");
    // The spawn outside the transaction was transaction 1; the three edits share id 2.
    CHECK(Room::number(committed, "transaction") == 2);
    const auto& journal = room.world.journal();
    REQUIRE(journal.size() == 4);
    CHECK(journal[0].transaction == 1);
    CHECK(journal[3].transaction == 2);

    // A refused txn_begin inside an open transaction does not reset its budgets.
    room.ok("txn_begin");
    for (int i = 0; i < 3; ++i) {
        room.ok("transform_set", std::format(R"({{"id":{},"value":{{"position":[1,3,0]}}}})", id));
    }
    CHECK(room.error("txn_begin").contains("already open"));
    CHECK(room.error("transform_set",
                     std::format(R"({{"id":{},"value":{{"position":[2,3,0]}}}})", id))
              .contains("budget"));
    room.ok("txn_rollback");
    // A session without a renderer refuses captures instead of crashing.
    CHECK(room.error("view_capture").contains("no renderer"));
    CHECK(room.error("view_pick", R"({"u":0.5,"v":0.5})").contains("no renderer"));
    // An empty transaction reports no id.
    room.ok("txn_begin");
    CHECK_FALSE(room.ok("txn_commit").contains("transaction"));

    Room slow(Policy{.maxTransactionTime = std::chrono::seconds{-1}});
    slow.ok("txn_begin");
    CHECK(slow.error("entity_spawn", R"({"components":{}})").contains("time budget"));
    CHECK(slow.error("txn_begin").contains("already open"));
    CHECK(slow.error("txn_commit").contains("time budget"));
    slow.ok("txn_rollback");
}

TEST_CASE("a layout row never strands its transaction when the time budget has passed") {
    Room slow(Policy{.maxTransactionTime = std::chrono::seconds{-1}});
    floorOf(slow);
    const std::uint64_t a = slow.spawnBox("a", 0.0, 3.0, 0.0, false);
    const std::uint64_t b = slow.spawnBox("b", 0.0, 3.0, 0.0, false);
    const std::string row =
        std::format(R"({{"ids":[{},{}],"start":[-2,0],"direction":[1,0],"spacing":2}})", a, b);
    // A private transaction ends within the call: the budget across calls does not apply.
    const std::size_t journaled = slow.world.journal().size();
    slow.ok("layout_row", row);
    CHECK_FALSE(slow.world.transactionOpen());
    CHECK(slow.world.journal().size() == journaled + 2);
    CHECK(slow.transform(a).position.x == doctest::Approx(-2.0));
    // An expired caller transaction refuses the row before moving anything and stays open.
    slow.ok("txn_begin");
    CHECK(slow.error("layout_row",
                     std::format(R"({{"ids":[{},{}],"start":[5,0],"direction":[1,0],"spacing":2}})",
                                 a, b))
              .contains("time budget"));
    CHECK(slow.world.transactionOpen());
    CHECK(slow.transform(a).position.x == doctest::Approx(-2.0));
    slow.ok("txn_rollback");
}

TEST_CASE("layout primitives look past characters, which queries report") {
    Room room;
    floorOf(room);
    const std::uint64_t crate = room.spawnBox("crate", 0.0, 5.0, 0.0, false);
    room.ok("entity_spawn",
            R"({"name":"walker","components":{"Transform":{"position":[0,0,0]},"Character":{}}})");
    CHECK(room.ok("query_raycast", R"({"origin":[0,3,0],"direction":[0,-1,0]})")
              .contains("\"name\":\"walker\""));
    room.ok("layout_place_on", std::format(R"({{"id":{}}})", crate));
    CHECK(room.transform(crate).position.y == doctest::Approx(0.501).epsilon(1e-4));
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
    room.ok("layout_next_to",
            std::format(R"({{"id":{},"anchor":{},"side":"+x","gap":0.25}})", c, a));
    CHECK(room.transform(c).position.x == doctest::Approx(1.25).epsilon(1e-4));
    CHECK(room.transform(c).position.y == doctest::Approx(0.501).epsilon(1e-4));

    // Raycast and overlap queries see the result.
    const std::string hit = room.ok("query_raycast", R"({"origin":[0,10,0],"direction":[0,-1,0]})");
    CHECK(Room::number(hit, "id") == b);
    const std::string over =
        room.ok("query_overlap", R"({"center":[0,0,0],"half_extents":[0.4,0.4,0.4]})");
    CHECK(over.contains(std::format("\"id\":{}", a)));
    CHECK(over.contains(std::format("\"id\":{}", floor)));

    // A row narrower than the crates is refused before anything moves.
    CHECK(
        room.error("layout_row",
                   std::format(
                       R"({{"ids":[{},{}],"start":[-5,5],"direction":[1,0],"spacing":0.5}})", a, c))
            .contains("spacing"));
    // A pillar beside c's slot: a is placed, c would penetrate the pillar, so a moves back too.
    room.ok(
        "entity_spawn",
        R"({"name":"pillar","components":{"Transform":{"position":[-2.2,3,5]},"RigidBody":{"motion":"Static","halfExtents":[0.5,3,0.5]}}})");
    const runtime::Transform before = room.transform(a);
    CHECK(room.error("layout_row",
                     std::format(
                         R"({{"ids":[{},{}],"start":[-5,5],"direction":[1,0],"spacing":2}})", a, c))
              .contains("penetrate"));
    CHECK(room.transform(a).position.x == doctest::Approx(before.position.x));
    CHECK_FALSE(room.world.transactionOpen());
    room.ok(
        "layout_row",
        std::format(R"({{"ids":[{},{}],"start":[-5,-8],"direction":[1,0],"spacing":2}})", a, c));
    CHECK(room.transform(c).position.x == doctest::Approx(-3.0));
    CHECK(room.transform(c).position.y == doctest::Approx(0.501).epsilon(1e-4));
    CHECK(room.error("layout_place_on", std::format(R"({{"id":{},"at":[100,100]}})", a))
              .contains("no surface"));
}

TEST_CASE("sim_step runs ticks for hosts that do not advance the simulation") {
    Room room;
    room.ok(
        "script_load",
        R"({"name":"count","source":"function tick(self)\n local s = kagami.get(self, \"ScriptState\")\n s.values[1] = s.values[1] + 1\n kagami.set(self, \"ScriptState\", s)\nend"})");
    const std::uint64_t id = Room::number(
        room.ok("entity_spawn",
                R"({"components":{"Transform":{},"Script":{"name":"count"},"ScriptState":{}}})"),
        "id");
    CHECK(Room::number(room.ok("sim_step", R"({"ticks":3})"), "tick") == 3);
    const auto* state =
        room.world.registry().get<runtime::ScriptState>(runtime::entityFromPacked(id));
    REQUIRE(state != nullptr);
    CHECK(state->values[0] == 3.0);
    CHECK(room.error("sim_step", R"({"ticks":0})").contains("ticks"));
    CHECK(room.error("sim_step", R"({"ticks":601})").contains("ticks"));
    CHECK(room.error("sim_step", R"({"ticks":1.5})").contains("ticks"));
    room.ok("txn_begin");
    CHECK(room.error("sim_step", R"({"ticks":1})").contains("transaction"));
    room.ok("txn_rollback");
    CHECK(room.world.tickIndex() == 3);

    // Server info reports the project version rather than a hardcoded string.
    const auto init = room.session.handle(R"({"jsonrpc":"2.0","id":1,"method":"initialize"})");
    REQUIRE(init.has_value());
    CHECK(init.value_or("").contains(R"("version":"0.0.0")"));
}

TEST_CASE("sim_step stops when a script requests a level and reports the pending level") {
    const test::ScratchDir directory("step-level");
    const auto library = test::CollisionAssets(directory.path()).open();
    Room room({}, library.get());
    const std::string guid = toString(test::kCrates);
    room.ok(
        "script_load",
        std::format(
            R"({{"name":"door","source":"function tick(self)\n local s = kagami.get(self, 'ScriptState')\n s.values[1] = s.values[1] + 1\n kagami.set(self, 'ScriptState', s)\n if s.values[1] == 2 then kagami.load_level('{}', {{ keep = {{ self }} }}) end\nend"}})",
            guid));
    const std::uint64_t hero = Room::number(
        room.ok("entity_spawn",
                R"({"name":"hero","components":{"Script":{"name":"door"},"ScriptState":{}}})"),
        "id");

    const std::string first = room.ok("sim_step", R"({"ticks":10})");
    CHECK(Room::number(first, "tick") == 2);
    CHECK(Room::number(first, "ticks_done") == 2);
    CHECK(
        first.contains(std::format(R"("pending_level":{{"scene":"{}","keep":[{}]}})", guid, hero)));

    // Calling sim_step again while the request is still pending does not advance further.
    const std::string second = room.ok("sim_step", R"({"ticks":5})");
    CHECK(Room::number(second, "tick") == 2);
    CHECK(Room::number(second, "ticks_done") == 0);
    CHECK(second.contains(std::format(R"("scene":"{}")", guid)));
}

TEST_CASE("layout rows ignore their members, stay atomic and bound rotated round shapes") {
    Room room;
    floorOf(room);
    // Three crates spawned on one spot: each member must rest on the floor, not on a sibling
    // that has not moved yet.
    const std::uint64_t a = room.spawnBox("a", 0.0, 3.0, 0.0, false);
    const std::uint64_t b = room.spawnBox("b", 0.0, 3.0, 0.0, false);
    const std::uint64_t c = room.spawnBox("c", 0.0, 3.0, 0.0, false);
    room.ok("layout_row",
            std::format(R"({{"ids":[{},{},{}],"start":[-2,0],"direction":[1,0],"spacing":2}})", a,
                        b, c));
    for (const std::uint64_t id : {a, b, c}) {
        CHECK(room.transform(id).position.y == doctest::Approx(0.501).epsilon(1e-4));
    }
    CHECK(room.error("layout_row",
                     std::format(R"({{"ids":[{},{}],"start":[0,0],"direction":[1,0],"spacing":2}})",
                                 a, a))
              .contains("repeats"));

    // Inside the caller's transaction, a refused row moves nothing either.
    room.ok(
        "entity_spawn",
        R"({"name":"pillar","components":{"Transform":{"position":[2,3,5]},"RigidBody":{"motion":"Static","halfExtents":[0.5,3,0.5]}}})");
    room.ok("txn_begin");
    CHECK(room.error("layout_row",
                     std::format(R"({{"ids":[{},{}],"start":[0,5],"direction":[1,0],"spacing":2}})",
                                 a, b))
              .contains("penetrate"));
    CHECK(room.transform(a).position.x == doctest::Approx(-2.0));
    room.ok("txn_commit");

    // A sphere rotated off its axes still rests with its bottom on the floor.
    const std::uint64_t ball = Room::number(
        room.ok(
            "entity_spawn",
            R"({"name":"ball","components":{"Transform":{"position":[5,4,5],"rotation":[0.3535534,0.1464466,0.3535534,0.8535534]},"RigidBody":{"motion":"Static","shape":"Sphere","radius":0.5}}})"),
        "id");
    room.ok("layout_place_on", std::format(R"({{"id":{}}})", ball));
    CHECK(room.transform(ball).position.y == doctest::Approx(0.501).epsilon(1e-4));

    // A shape offset from its entity rests on its own bottom.
    const std::uint64_t raised = Room::number(
        room.ok(
            "entity_spawn",
            R"({"name":"raised","components":{"Transform":{"position":[-5,4,-5]},"RigidBody":{"motion":"Static","halfExtents":[0.5,0.25,0.5],"offset":[0,0.75,0],"offsetRotation":[0,0,0.7071068,0.7071068]}}})"),
        "id");
    room.ok("layout_place_on", std::format(R"({{"id":{}}})", raised));
    CHECK(room.transform(raised).position.y == doctest::Approx(0.001 - 0.25).epsilon(1e-4));

    // Degenerate query input is refused instead of reaching the physics engine.
    CHECK(room.error("query_overlap",
                     R"({"center":[0,0,0],"half_extents":[1,1,1],"rotation":[0,0,0,0]})")
              .contains("non-zero quaternion"));
    CHECK(room.error("query_overlap", R"({"center":[0,0,0],"half_extents":[0,1,1]})")
              .contains("half_extents"));
    CHECK(room.error("query_raycast", R"({"origin":[0,5,0],"direction":[1.7e308,1.7e308,1.7e308]})")
              .contains("non-zero direction"));
    CHECK(room.error("entity_spawn",
                     R"({"components":{"Transform":{"position":[0,0,0],"scale":[1e300,1,1]}}})")
              .contains("range"));
}

TEST_CASE("a body with a cooked collider is placed by the bounds of the scaled collider") {
    const test::ScratchDir dir("mcp-collision");
    const auto library = test::CollisionAssets(dir.path()).open();
    Room room({}, library.get());
    floorOf(room);
    const auto body = [](const Guid& collider, std::string_view members) {
        return std::format(
            R"({{"components":{{"Transform":{{"position":[0,4,0]}},"RigidBody":{{"shape":"Collider","collider":"{}"{}}}}}}})",
            toString(collider), members);
    };
    const std::uint64_t crate = Room::number(
        room.ok("entity_spawn", body(test::kHull, R"(,"motion":"Static","shapeScale":[1,3,1])")),
        "id");
    room.ok("layout_place_on", std::format(R"({{"id":{}}})", crate));
    CHECK(room.transform(crate).position.y == doctest::Approx(1.501).epsilon(1e-3));

    CHECK(room.error("entity_spawn", body(test::kSheet, "")).contains("no inside"));
    CHECK(room.error("entity_spawn", body(test::kNoPhysics, "")).contains("not in the manifest"));
}

TEST_CASE("scripts load over MCP, run each tick and report their failures") {
    Room room;
    // Program text may hold newlines and comparison operators. The script *name* has its own
    // character rule, so `a;b` is refused for that reason, not for looking like shell syntax.
    room.ok(
        "script_load",
        R"({"name":"rise","source":"function tick(self)\n  local t = kagami.get(self, 'Transform')\n  if t.position[2] < 10 then\n    kagami.set(self, 'Transform', { position = { 0, t.position[2] + 1, 0 } })\n  end\nend"})");
    CHECK(room.error("script_load", R"({"name":"a;b","source":"function tick() end"})")
              .contains("script names are"));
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

TEST_CASE("tool calls reject mistyped, missing and unknown arguments against the catalog") {
    const test::ScratchDir dir("mcp-arg-validation");
    const auto library = test::CollisionAssets(dir.path()).open();
    Room room({}, library.get());
    auto assets = runtime::AssetLibrary::open(dir.path());
    REQUIRE(assets.has_value());
    room.assets = std::move(*assets);
    floorOf(room);
    const std::uint64_t a = room.spawnBox("hero", 0.0, 2.0, 0.0, false);
    const std::uint64_t b = room.spawnBox("anchor", 3.0, 2.0, 0.0, false);
    const std::string sceneGuid = toString(test::kCrates);

    // Every case from #339 fails instead of silently falling back to defaults or dropping fields.
    CHECK(room.error("level_load", std::format(R"({{"scene":"{}","keep":"hero"}})", sceneGuid))
              .contains("keep"));
    CHECK(room.world.registry().alive(runtime::entityFromPacked(a))); // World was not replaced.
    CHECK(room.error("animate", std::format(R"({{"id":{},"root_motion":1}})", a))
              .contains("root_motion"));
    CHECK(
        room.error("query_raycast", R"({"origin":[0,5,0],"direction":[0,-1,0],"max_distance":"5"})")
            .contains("max_distance"));
    CHECK(room.error("layout_next_to",
                     std::format(R"({{"id":{},"anchor":{},"side":"+x","gap":"1"}})", a, b))
              .contains("gap"));

    // Unknown/misspelled optional arguments and extra arguments on zero-arg tools are rejected.
    CHECK(room.error("scene_describe", R"({"extra":1})").contains("unknown argument 'extra'"));
    CHECK(room.error("layout_next_to",
                     std::format(R"({{"id":{},"anchor":{},"side":"+x","gapp":0.5}})", a, b))
              .contains("unknown argument 'gapp'"));
    CHECK(room.error("level_load", std::format(R"({{"scene":"{}","kep":["hero"]}})", sceneGuid))
              .contains("unknown argument 'kep'"));
    CHECK(room.error("query_raycast", R"({"origin":[0,5,0],"direction":[0,-1,0],"max_dist":10})")
              .contains("unknown argument 'max_dist'"));

    // Nested element and map value type errors are caught too.
    CHECK(room.error("level_load", std::format(R"({{"scene":"{}","keep":[true]}})", sceneGuid))
              .contains("keep[0]"));
    CHECK(room.error("animate", std::format(R"({{"id":{},"parameters":{{"speed":"fast"}}}})", a))
              .contains("parameters.speed"));
}

} // namespace
} // namespace kagami::agent_mcp
