// SPDX-License-Identifier: Apache-2.0
// ui_describe and ui_activate over a live UI document (docs/ui.md §6.6).
#include <kagami/agent_mcp/session.hpp>
#include <kagami/core/json.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::agent_mcp {
namespace {

constexpr std::string_view kMenu = R"({
  "defaultLocale":"en",
  "locales":{"en":{}},
  "root":{"kind":"box","id":"root","children":[
    {"kind":"button","id":"go","text":"Play","width":80,"height":20},
    {"kind":"toggle","id":"fast","width":40,"height":20},
    {"kind":"slider","id":"speed","width":80,"height":20},
    {"kind":"text_field","id":"secret","purpose":"password","text":"hunter2","width":80,"height":20},
    {"kind":"button","id":"broken","width":80,"height":20},
    {"kind":"list","id":"rows","width":80,"height":10,"rowHeight":10,"children":[
      {"kind":"button","id":"row0"},{"kind":"button","id":"row1"},
      {"kind":"button","id":"row2"},{"kind":"button","id":"row3"}
    ]}
  ]},
  "bindings":[
    {"node":"speed","property":"value","source":"ecs","entity":"menu","key":"Spin.radiansPerSecond"},
    {"node":"fast","property":"value","source":"luau","entity":"menu","key":"1"}
  ],
  "dispatch":[
    {"node":"go","event":"activate","action":"start"},
    {"node":"go","event":"activate","script":"menu.confirm"},
    {"node":"broken","event":"activate","script":"menu.missing"}
  ]
})";

template <typename T>
T must(Result<T> result) {
    REQUIRE(result.has_value());
    return std::move(*result);
}

runtime::World makeWorld() {
    auto world = must(runtime::World::create(runtime::Registry{}));
    must(world.apply(runtime::SetScript{.name = "menu", .source = R"(
function tick(self) end
function confirm(self)
    local s = kagami.get(self, "ScriptState")
    s.values[2] = s.values[2] + 1
    kagami.set(self, "ScriptState", s)
end
)"}));
    runtime::Script script{};
    std::ranges::copy(std::string_view("menu"), script.name.begin());
    must(world.apply(runtime::SpawnEntity{.name = "menu",
                                          .spin = runtime::Spin{.radiansPerSecond = 0.25F},
                                          .script = script,
                                          .scriptState = runtime::ScriptState{}}));
    return world;
}

runtime::ActionMapper makeMapper() {
    return runtime::ActionMapper(
        must(runtime::ActionMap::create({{.name = "start", .kind = runtime::ActionKind::Button}})));
}

struct Menu {
    runtime::World world = makeWorld();
    runtime::ActionMapper mapper = makeMapper();
    render_2d::FontLibrary fonts;
    runtime::UiRuntime ui = must(runtime::UiRuntime::load(kMenu, fonts, {}, mapper.map()));
    Session session;

    explicit Menu(Policy policy = {})
        : session({.world = &world, .ui = &ui, .input = &mapper}, std::move(policy)) {
        ui.layout({200, 200, 1.0});
        REQUIRE(ui.syncBindings(world).has_value());
    }

    std::string call(std::string_view tool, std::string_view arguments, bool fails = false) {
        const ToolOutput out = session.callTool(tool, arguments);
        INFO(tool << " " << arguments << " -> " << out.json);
        REQUIRE(out.isError == fails);
        return out.json;
    }
    [[nodiscard]] float scriptValue(std::string_view key) const {
        return std::get<float>(
            must(world.readUiValue(runtime::UiBindingSource::Luau, "menu", key)));
    }
};

/// The node `id` in a ui_describe result, as JSON text.
std::string node(const std::string& description, std::string_view id) {
    const auto doc = json::read(description);
    REQUIRE(doc.has_value());
    const yyjson_val* nodes = yyjson_obj_get(yyjson_doc_get_root(doc->get()), "nodes");
    for (std::size_t i = 0; i < yyjson_arr_size(nodes); ++i) {
        const yyjson_val* item = yyjson_arr_get(nodes, i);
        if (yyjson_get_str(yyjson_obj_get(item, "id")) == id) {
            const json::MutDoc copy(yyjson_mut_doc_new(nullptr));
            yyjson_mut_doc_set_root(copy.get(), yyjson_val_mut_copy(copy.get(), item));
            return json::write(copy.get(), YYJSON_WRITE_NOFLAG);
        }
    }
    FAIL("no node " << id);
    return {};
}

} // namespace

TEST_CASE("ui_describe reports the live tree and never a password") {
    Menu menu(Policy{.sceneEdit = false});
    const std::string all = menu.call("ui_describe", "{}");
    CHECK(node(all, "go") ==
          R"({"id":"go","parent":"root","kind":"button","text":"Play","visible":true,)"
          R"("rect":[0.0,0.0,200.0,20.0]})");
    CHECK(node(all, "speed").contains(R"("value":0.25)"));
    CHECK(node(all, "fast").contains(R"("value":false)"));
    CHECK(node(all, "secret").contains(R"("password":true)"));
    CHECK_FALSE(all.contains("hunter2"));
    CHECK(node(all, "row0").contains(R"("visible":true)"));
    CHECK(node(all, "row3") == R"({"id":"row3","parent":"rows","kind":"button","visible":false})");
    CHECK_FALSE(all.contains("focused"));
    // Pressing a node changes the simulation, so a read-only session may not.
    CHECK(menu.call("ui_activate", R"({"id":"go"})", true).contains("scene edit capability"));
}

TEST_CASE("ui_activate acts at the next tick, once, and refuses what a player cannot press") {
    Menu menu;
    menu.call("ui_activate", R"({"id":"go"})");
    menu.call("ui_activate", R"({"id":"fast"})");
    CHECK(menu.scriptValue("2") == 0.0F);
    CHECK(menu.call("ui_describe", "{}").contains(R"("focused":"fast")"));
    menu.call("sim_step", R"({"ticks":1})");
    CHECK(runtime::pressed(menu.world.actions(), menu.mapper.map().slot(0)));
    menu.call("sim_step", R"({"ticks":2})");
    CHECK_FALSE(runtime::pressed(menu.world.actions(), menu.mapper.map().slot(0)));
    CHECK(menu.scriptValue("1") == 1.0F);
    CHECK(menu.scriptValue("2") == 1.0F);
    CHECK(node(menu.call("ui_describe", "{}"), "fast").contains(R"("value":true)"));

    CHECK(menu.call("ui_activate", R"({"id":"nope"})", true).contains("no such UI node"));
    CHECK(menu.call("ui_activate", R"({"id":"speed"})", true).contains("not a button"));
    CHECK(menu.call("ui_activate", R"({"id":"row3"})", true).contains("not visible"));
    CHECK(menu.call("ui_activate", "{}", true).contains("needs the id"));
    menu.call("txn_begin", "{}");
    CHECK(menu.call("ui_activate", R"({"id":"go"})", true).contains("roll back first"));
    menu.call("txn_rollback", "{}");
    CHECK_FALSE(menu.call("sim_step", R"({"ticks":1})").contains("ui_error"));
    menu.call("ui_activate", R"({"id":"broken"})");
    CHECK(menu.call("sim_step", R"({"ticks":1})").contains("ui_error"));
}

TEST_CASE("ui_activate keeps its place after input the player already made") {
    Menu menu;
    const auto at = [&](std::uint64_t time, platform::WindowEventPayload payload) {
        menu.ui.push(menu.mapper, platform::WindowEvent{time, std::move(payload)});
    };
    // The player turns the toggle on, then the agent turns it off, before one tick.
    at(10, platform::MouseMoveEvent{10.0, 30.0});
    at(11, platform::MouseButtonEvent{platform::MouseButton::Left, true});
    at(12, platform::MouseButtonEvent{platform::MouseButton::Left, false});
    menu.call("ui_activate", R"({"id":"fast"})");
    REQUIRE(menu.ui.applyInput(menu.world, menu.mapper, 20).has_value());
    CHECK(menu.scriptValue("1") == 0.0F);
}

TEST_CASE("a session driven by ui_activate replays to the same hashes without the UI") {
    Menu menu;
    const runtime::Snapshot start = menu.world.snapshot();
    const std::size_t journaled = menu.world.journal().size();
    std::vector<std::uint64_t> hashes;
    for (const std::string_view id : {"go", "fast", "", "go", ""}) {
        if (!id.empty()) {
            menu.call("ui_activate", std::string(R"({"id":")") + std::string(id) + R"("})");
        }
        menu.call("sim_step", R"({"ticks":1})");
        hashes.push_back(menu.world.stateHash());
    }
    const auto& all = menu.world.journal();
    const std::vector<runtime::JournalEntry> journal(
        all.begin() + static_cast<std::ptrdiff_t>(journaled), all.end());
    CHECK_FALSE(journal.empty());
    CHECK(must(runtime::World::replay(start, journal, hashes.size())) == hashes);
}

TEST_CASE("UI tools say so when the session has no UI") {
    auto world = must(runtime::World::create(runtime::Registry{}));
    Session session({.world = &world}, Policy{});
    CHECK(session.callTool("ui_describe", "{}").json.contains("no UI"));
    CHECK(session.callTool("ui_activate", R"({"id":"go"})").json.contains("no UI"));
}

} // namespace kagami::agent_mcp
