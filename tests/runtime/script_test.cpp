// SPDX-License-Identifier: Apache-2.0
// Luau host (Charter §19.4): stateless per-tick handlers whose only memory is ECS components,
// a sandbox without filesystem/network/wall clock, contained errors and budgets, and rollback /
// replay determinism with script-driven state (roadmap Planning Rule 6).
#include "script_values.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>
#include <lua.h>
#include <lualib.h>

#include <array>
#include <cstdint>
#include <cstring>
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

World makeWorld() {
    auto world = World::create(Registry{});
    REQUIRE(world.has_value());
    world->setJournaling(true);
    return std::move(*world);
}

void load(World& world, std::string name, std::string source) {
    const auto loaded =
        world.apply(SetScript{.name = std::move(name), .source = std::move(source)});
    INFO((loaded ? std::string{} : loaded.error().message));
    REQUIRE(loaded.has_value());
}

Script scriptNamed(std::string_view name) {
    Script script;
    std::memcpy(script.name.data(), name.data(), name.size());
    return script;
}

Entity spawnScripted(World& world, std::string_view script, Transform transform = {}) {
    const auto spawned = world.apply(SpawnEntity{.name = std::string(script),
                                                 .light = Light{.kind = LightKind::Spot},
                                                 .script = scriptNamed(script),
                                                 .scriptState = ScriptState{},
                                                 .transform = transform});
    REQUIRE(spawned.has_value());
    return spawned->entity;
}

const ScriptState& stateOf(const World& world, Entity entity) {
    const auto* state = world.registry().get<ScriptState>(entity);
    REQUIRE(state != nullptr);
    return *state;
}

/// Counts in ScriptState and in a global; moves up 1 cm and brightens a light every tick.
constexpr std::string_view kCounter = R"(
counter = (counter or 0) + 1 -- a global: must not survive to the next tick
function tick(self)
    local s = kagami.get(self, "ScriptState")
    s.values[1] = s.values[1] + 1
    s.values[2] = counter
    s.values[3] = kagami.random()
    kagami.set(self, "ScriptState", s)
    local t = kagami.get(self, "Transform")
    t.position[2] = t.position[2] + 0.01
    kagami.set(self, "Transform", { position = t.position })
    kagami.set(self, "Light", { intensity = s.values[1] * 10 })
end
)";

TEST_CASE("script handlers are stateless and keep their state in components") {
    World world = makeWorld();
    load(world, "counter", std::string(kCounter));
    const Entity a = spawnScripted(world, "counter");
    for (int i = 0; i < 5; ++i) {
        world.tick();
    }
    CHECK(world.scriptErrors().empty());
    const ScriptState& state = stateOf(world, a);
    CHECK(state.values[0] == 5.0);
    CHECK(state.values[1] == 1.0); // The global restarted every tick.
    CHECK(state.values[2] >= 0.0);
    CHECK(state.values[2] < 1.0);
    CHECK(world.registry().get<Transform>(a)->position.y == doctest::Approx(0.05));
    CHECK(world.registry().get<Light>(a)->intensity == doctest::Approx(50.0F));
}

TEST_CASE("scripts read the action input of the tick by slot") {
    World world = makeWorld();
    load(world, "reader", R"(
function tick(self)
    local s = kagami.get(self, "ScriptState")
    s.values[1] = kagami.held(63) and 1 or 0
    s.values[2] = kagami.pressed(2) and 1 or 0
    s.values[3] = kagami.released(2) and 1 or 0
    s.values[4] = kagami.axis(15)
    s.values[5] += pcall(kagami.held, 64) and 1 or 0
    s.values[5] += pcall(kagami.axis, 16) and 1 or 0
    s.values[5] += pcall(kagami.axis, 0.5) and 1 or 0
    s.values[5] += pcall(kagami.axis, -1) and 1 or 0
    kagami.set(self, "ScriptState", s)
end
)");
    const Entity reader = spawnScripted(world, "reader");
    ActionState actions{.held = (std::uint64_t{1} << 63U) | 4U, .pressed = 4U};
    actions.axes.at(15) = -0.5F;
    REQUIRE(world.apply(SetActionState{actions}).has_value());
    world.tick();
    CHECK(world.scriptErrors().empty());
    CHECK(stateOf(world, reader).values == std::array{1.0, 1.0, 0.0, -0.5, 0.0, 0.0, 0.0, 0.0});
    REQUIRE(world.apply(SetActionState{{.released = 4U}}).has_value());
    world.tick();
    CHECK(stateOf(world, reader).values == std::array{0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0});
}

// Audit #96 A01: the handler loop must visit every live entity, not stop at the next allocation
// index (the top of the free list after a removal).
TEST_CASE("scripts keep running on every entity after removals and slot reuse") {
    auto jobs = JobSystem::create({.workerCount = 2});
    REQUIRE(jobs.has_value());
    auto created = World::create(Registry{}, jobs->get());
    REQUIRE(created.has_value());
    created->setJournaling(true);
    World world = std::move(*created);
    load(world, "counter", std::string(kCounter));
    const Entity a = spawnScripted(world, "counter");
    const Entity b = spawnScripted(world, "counter");
    const Entity c = spawnScripted(world, "counter");
    const Entity d = spawnScripted(world, "counter");
    world.tick();
    REQUIRE(world.apply(RemoveEntity{.entity = a}).has_value());
    REQUIRE(world.apply(RemoveEntity{.entity = c}).has_value());
    world.tick();
    CHECK(stateOf(world, b).values[0] == 2.0);
    CHECK(stateOf(world, d).values[0] == 2.0);

    // A rolled-back removal leaves every script running.
    REQUIRE(world.begin());
    REQUIRE(world.apply(RemoveEntity{.entity = b}).has_value());
    REQUIRE(world.rollback());
    world.tick();
    CHECK(stateOf(world, b).values[0] == 3.0);
    CHECK(stateOf(world, d).values[0] == 3.0);

    // Replay from a snapshot with holes ticks the same entities as the live world.
    const Snapshot holes = world.snapshot();
    std::vector<std::uint64_t> live;
    for (int i = 0; i < 3; ++i) {
        world.tick();
        live.push_back(world.stateHash());
    }
    const auto replayed = World::replay(holes, {}, live.size(), jobs->get());
    REQUIRE(replayed.has_value());
    CHECK(*replayed == live);
    CHECK(stateOf(world, b).values[0] == 6.0);

    // A new entity reuses a freed slot; all three run.
    const Entity e = spawnScripted(world, "counter");
    world.tick();
    CHECK(world.scriptErrors().empty());
    CHECK(stateOf(world, b).values[0] == 7.0);
    CHECK(stateOf(world, d).values[0] == 7.0);
    CHECK(stateOf(world, e).values[0] == 1.0);
}

TEST_CASE("the sandbox has no filesystem, network, wall clock or VM introspection") {
    World world = makeWorld();
    load(world, "probe", R"(
function tick(self)
    local hidden = 0
    for _, name in { "os", "io", "debug", "require", "print", "getfenv", "setfenv",
                     "gcinfo", "collectgarbage", "loadstring", "dofile", "coroutine" } do
        if _G[name] ~= nil then hidden = hidden + 1 end
    end
    if math.random ~= nil or math.randomseed ~= nil then hidden = hidden + 100 end
    local ok = pcall(function() math.pi = 3 end)
    if ok then hidden = hidden + 1000 end
    kagami.set(self, "ScriptState", { values = { hidden, 0, 0, 0, 0, 0, 0, 0 } })
end
)");
    const Entity e = spawnScripted(world, "probe");
    world.tick();
    CHECK(world.scriptErrors().empty());
    CHECK(stateOf(world, e).values[0] == 0.0);
}

TEST_CASE("errors and budget overruns abort only the failing handler and its writes") {
    World world = makeWorld();
    load(world, "loop", R"(
function tick(self)
    kagami.set(self, "ScriptState", { values = { 7, 0, 0, 0, 0, 0, 0, 0 } })
    while true do end
end
)");
    load(world, "hog", R"(
function tick(self)
    local t = {}
    for i = 1, 1e9 do t[i] = string.rep("x", 1024) .. i end
end
)");
    load(world, "bad", R"(
function tick(self)
    kagami.set(self, "Transform", { position = { 0, 0/0, 0 } })
end
)");
    load(world, "counter", std::string(kCounter));
    const Entity loop = spawnScripted(world, "loop");
    spawnScripted(world, "hog");
    spawnScripted(world, "bad");
    const Entity good = spawnScripted(world, "counter");
    // A script name that is not loaded is reported, not fatal.
    spawnScripted(world, "missing");
    world.tick();
    world.tick();
    CHECK(stateOf(world, loop).values[0] == 0.0); // The write before the overrun was dropped.
    CHECK(stateOf(world, good).values[0] == 2.0);
    const auto& errors = world.scriptErrors();
    REQUIRE(errors.size() == 8);
    CHECK(errors[0].entity == loop);
    CHECK(errors[0].message.contains("instruction budget"));
    CHECK((errors[1].message.contains("memory") || errors[1].message.contains("budget")));
    CHECK(errors[2].message.contains("Transform.position"));
    CHECK(errors[3].message.contains("no script named 'missing'"));
    CHECK(errors[4].tick == 1);
}

TEST_CASE("hostile handlers cannot starve others, outrun the budget or observe addresses") {
    World world = makeWorld();
    // Fills the memory budget inside pcall and returns normally; its garbage must not make the
    // next handler fail.
    load(world, "hoard", R"(
function tick(self)
    pcall(function()
        local t = {}
        for i = 1, 1e6 do t[i] = buffer.create(1048576) end
    end)
end
)");
    // Host calls scan the pending writes, and plain search runs without interrupts: both are
    // charged against the instruction budget.
    load(world, "writes", R"(
function tick(self)
    for i = 1, 20000 do kagami.set(self, "ScriptState", { values = { i, 0, 0, 0, 0, 0, 0, 0 } }) end
    for i = 1, 20000 do kagami.get(999999, "Transform") end
end
)");
    load(world, "find", R"(
function tick(self)
    string.find(string.rep("a", 400000), string.rep("a", 200000) .. "b", 1, true)
end
)");
    load(world, "split", R"(
function tick(self)
    string.split(string.rep("a", 400000), string.rep("a", 200000) .. "b")
end
)");
    // Reference values print as their type, never as a heap address.
    load(world, "address", R"(
function tick(self)
    local same = tostring({}) == "table" and string.format("%s", print or tick) == "function"
        and tostring(setmetatable({}, { __tostring = function() return "named" end })) == "named"
        and tostring(12) == "12"
    kagami.set(self, "ScriptState", { values = { same and 1 or 0, 0, 0, 0, 0, 0, 0, 0 } })
end
)");
    spawnScripted(world, "hoard");
    const Entity innocent = spawnScripted(world, "address");
    const Entity writes = spawnScripted(world, "writes");
    spawnScripted(world, "find");
    spawnScripted(world, "split");
    world.tick();
    CHECK(stateOf(world, innocent).values[0] == 1.0);
    const auto& errors = world.scriptErrors();
    REQUIRE(errors.size() == 3);
    CHECK(errors[0].entity == writes);
    for (const ScriptError& error : errors) {
        CAPTURE(error.message);
        CHECK(error.message.contains("instruction budget"));
    }
}

TEST_CASE("O(n) Luau library calls are charged against the instruction budget") {
    constexpr std::array<std::pair<std::string_view, std::string_view>, 12> kCases{{
        {"buffer_fill", R"(
function tick(self)
    local b = buffer.create(1048576)
    for i = 1, 300 do buffer.fill(b, 0, 1) end
end
)"},
        {"buffer_copy", R"(
function tick(self)
    local a = buffer.create(1048576)
    local b = buffer.create(1048576)
    for i = 1, 300 do buffer.copy(a, 0, b) end
end
)"},
        {"table_find", R"(
function tick(self)
    local t = table.create(100000, 1)
    for i = 1, 100 do table.find(t, 2) end
end
)"},
        {"table_concat", R"(
function tick(self)
    local t = table.create(50000, "ab")
    for i = 1, 200 do table.concat(t, ",") end
end
)"},
        {"table_move", R"(
function tick(self)
    local a = table.create(100000, 1)
    local b = table.create(100000, 0)
    for i = 1, 100 do table.move(a, 1, 100000, 1, b) end
end
)"},
        {"table_clone_array", R"(
function tick(self)
    local t = table.create(100000, 1)
    for i = 1, 100 do table.clone(t) end
end
)"},
        {"table_clone_hash", R"(
function tick(self)
    local t = {}
    for i = 1, 16384 do t["k" .. i] = i end
    for i = 1, 600 do table.clone(t) end
end
)"},
        {"table_create", R"(
function tick(self)
    for i = 1, 100 do table.create(100000, 1) end
end
)"},
        {"string_rep", R"(
function tick(self)
    for i = 1, 1000 do string.rep("abcd", 100000) end
end
)"},
        {"string_reverse", R"(
function tick(self)
    local s = string.rep("abcd", 65536)
    for i = 1, 2000 do string.reverse(s) end
end
)"},
        {"string_upper", R"(
function tick(self)
    local s = string.rep("abcd", 65536)
    for i = 1, 2000 do string.upper(s) end
end
)"},
        {"string_lower", R"(
function tick(self)
    local s = string.rep("ABCD", 65536)
    for i = 1, 2000 do string.lower(s) end
end
)"},
    }};
    for (const auto& [name, source] : kCases) {
        CAPTURE(name);
        World world = makeWorld();
        load(world, std::string(name), std::string(source));
        spawnScripted(world, name);
        world.tick();
        REQUIRE(world.scriptErrors().size() == 1);
        CAPTURE(world.scriptErrors()[0].message);
        CHECK(world.scriptErrors()[0].message.contains("instruction budget"));
    }

    // Small normal calls keep their exact results and stay well inside the budget.
    World world = makeWorld();
    load(world, "normal", R"(
function tick(self)
    local b = buffer.create(4)
    buffer.fill(b, 0, 65)
    local c = buffer.create(4)
    buffer.copy(c, 0, b, 0, 4)
    local t = table.create(3, "x")
    local moved = table.create(3, "")
    table.move(t, 1, 3, 1, moved)
    local cloned = table.clone(moved)
    local ok = buffer.tostring(c) == "AAAA"
        and table.find(cloned, "x") == 1
        and table.concat(cloned, "-") == "x-x-x"
        and string.rep("ab", 3) == "ababab"
        and string.reverse("abc") == "cba"
        and string.upper("ab") == "AB"
        and string.lower("AB") == "ab"
    kagami.set(self, "ScriptState", { values = { ok and 1 or 0, 0, 0, 0, 0, 0, 0, 0 } })
end
)");
    const Entity normal = spawnScripted(world, "normal");
    world.tick();
    CHECK(world.scriptErrors().empty());
    CHECK(stateOf(world, normal).values[0] == 1.0);
}

TEST_CASE("scripts write only the components and bodies they may drive") {
    World world = makeWorld();
    load(world, "pushy", R"(
function tick(self)
    local ok, err = pcall(kagami.set, self, "RigidBody", {})
    if ok or not string.find(err, "cannot write") then error("RigidBody was writable") end
    kagami.set(self, "Transform", {})
end
)");
    const auto body = world.apply(SpawnEntity{.name = "crate",
                                              .rigidBody = RigidBody{},
                                              .script = scriptNamed("pushy"),
                                              .scriptState = ScriptState{}});
    REQUIRE(body.has_value());
    world.tick();
    REQUIRE(world.scriptErrors().size() == 1);
    CHECK(world.scriptErrors()[0].message.contains("kinematic"));
}

TEST_CASE("scripts drive an Animator; switching the clip restarts its interpolation") {
    World world = makeWorld();
    load(world, "mover", R"(
function tick(self)
    local a = kagami.get(self, "Animator")
    if kagami.tick() == 2 then
        kagami.set(self, "Animator", { clip = "jump", time = 0, playback = "Once" })
    elseif kagami.tick() == 4 then
        kagami.set(self, "Animator", { speed = 2 })
    end
end
)");
    const auto spawned = world.apply(SpawnEntity{
        .name = "hero", .script = scriptNamed("mover"), .animator = Animator{.time = 3.0}});
    REQUIRE(spawned.has_value());
    const auto now = [&] { return *world.registry().get<Animator>(spawned->entity); };
    for (int i = 0; i < 3; ++i) {
        world.tick();
    }
    CHECK(std::string_view(now().clip.data()) == "jump");
    CHECK(now().playback == Playback::Once);
    CHECK(now().time == 0.0);
    CHECK(now().previousTime == 0.0);
    for (int i = 0; i < 3; ++i) {
        world.tick();
    }
    CHECK(now().time == doctest::Approx(4.0 / 60.0));
    CHECK(now().previousTime == doctest::Approx(2.0 / 60.0));
    CHECK(world.scriptErrors().empty());
}

TEST_CASE("scripts cannot add a second Sun light") {
    World world = makeWorld();
    REQUIRE(world.apply(SpawnEntity{.name = "sun", .light = Light{.kind = LightKind::Sun}})
                .has_value());
    load(world, "usurper", R"(
function tick(self)
    local ok, err = pcall(kagami.set, self, "Light", { kind = "Sun" })
    if ok or not string.find(err, "Sun") then error("a second Sun was accepted") end
end
)");
    (void)spawnScripted(world, "usurper");
    world.tick();
    CHECK(world.scriptErrors().empty());
}

TEST_CASE("the one-Sun scan is charged for every slot, live or free") {
    World world = makeWorld();
    load(world, "scanner", R"(
function tick(self)
    for i = 1, 2000 do pcall(kagami.set, self, "Light", { kind = "Sun" }) end
end
)");
    (void)spawnScripted(world, "scanner");
    // Slot 1 freed last: the next create() reuses it, but the scan still walks every slot.
    const auto low = world.apply(SpawnEntity{.name = "low"});
    REQUIRE(low.has_value());
    REQUIRE(world.apply(SpawnEntity{.name = "sun", .light = Light{.kind = LightKind::Sun}})
                .has_value());
    for (int i = 0; i < 1000; ++i) {
        REQUIRE(world.apply(SpawnEntity{.name = "filler"}).has_value());
    }
    REQUIRE(world.apply(RemoveEntity{.entity = low->entity}).has_value());
    world.tick();
    REQUIRE(world.scriptErrors().size() == 1);
    CHECK(world.scriptErrors()[0].message.contains("instruction budget"));
}

TEST_CASE("the one-Sun rule counts the handler's own pending writes") {
    // ScriptState.values[1] names the other light; both start as Spot lights.
    constexpr std::string_view kPromote = R"(
function tick(self)
    local other = kagami.get(self, "ScriptState").values[1]
    if kagami.get(self, "ScriptState").values[2] == 1 then
        kagami.set(other, "Light", { kind = "Spot" })
    end
    kagami.set(self, "Light", { kind = "Sun" })
    kagami.set(other, "Light", { kind = "Sun" })
end
)";
    const auto run = [&](bool handoff) {
        World world = makeWorld();
        load(world, "promote", std::string(kPromote));
        const auto other = world.apply(SpawnEntity{
            .name = "other", .light = Light{.kind = handoff ? LightKind::Sun : LightKind::Spot}});
        REQUIRE(other.has_value());
        ScriptState state;
        state.values[0] = static_cast<double>(other->entity.packed());
        state.values[1] = handoff ? 1.0 : 0.0;
        const auto self = world.apply(SpawnEntity{.name = "self",
                                                  .light = Light{.kind = LightKind::Spot},
                                                  .script = scriptNamed("promote"),
                                                  .scriptState = state});
        REQUIRE(self.has_value());
        world.tick();
        REQUIRE(world.scriptErrors().size() == 1);
        CHECK(world.scriptErrors()[0].message.contains("one Sun"));
        // The failed handler commits nothing.
        CHECK(world.registry().get<Light>(self->entity)->kind == LightKind::Spot);
        CHECK(world.registry().get<Light>(other->entity)->kind ==
              (handoff ? LightKind::Sun : LightKind::Spot));
    };
    SUBCASE("two Spot lights promoted together") {
        run(false);
    }
    SUBCASE("a handoff that demotes the old Sun first, then promotes it back") {
        run(true);
    }
}

TEST_CASE("a handler may hand the Sun to another light after demoting the old one") {
    World world = makeWorld();
    load(world, "handoff", R"(
function tick(self)
    local old = kagami.get(self, "ScriptState").values[1]
    kagami.set(old, "Light", { kind = "Spot" })
    kagami.set(self, "Light", { kind = "Sun" })
end
)");
    const auto old =
        world.apply(SpawnEntity{.name = "old", .light = Light{.kind = LightKind::Sun}});
    REQUIRE(old.has_value());
    ScriptState state;
    state.values[0] = static_cast<double>(old->entity.packed());
    const auto self = world.apply(SpawnEntity{.name = "self",
                                              .light = Light{.kind = LightKind::Spot},
                                              .script = scriptNamed("handoff"),
                                              .scriptState = state});
    REQUIRE(self.has_value());
    world.tick();
    CHECK(world.scriptErrors().empty());
    CHECK(world.registry().get<Light>(self->entity)->kind == LightKind::Sun);
    CHECK(world.registry().get<Light>(old->entity)->kind == LightKind::Spot);
}

TEST_CASE("Luau String64 rejects an embedded NUL before writing the field") {
    const std::unique_ptr<lua_State, decltype(&lua_close)> state(luaL_newstate(), lua_close);
    REQUIRE(state != nullptr);
    lua_State* const vm = state.get();
    lua_newtable(vm);

    Name name{};
    const auto bytes = std::as_writable_bytes(std::span{&name, 1});
    lua_pushliteral(vm, "keep this");
    lua_setfield(vm, -2, "value");
    REQUIRE_FALSE(readStruct(vm, -1, reflection::kNameInfo, bytes));
    CHECK(std::string_view{name.value.data()} == "keep this");
    const auto before = name.value;

    lua_pushlstring(vm, "a\0b", 3);
    lua_setfield(vm, -2, "value");
    const auto error = readStruct(vm, -1, reflection::kNameInfo, bytes);
    CHECK(error.value_or("") == "Name.value: expected a string without NUL");
    CHECK(name.value == before);
}

TEST_CASE("Luau enum values and field names compare by full length, NUL included") {
    const std::unique_ptr<lua_State, decltype(&lua_close)> state(luaL_newstate(), lua_close);
    REQUIRE(state != nullptr);
    lua_State* const vm = state.get();

    Light light{};
    const auto bytes = std::as_writable_bytes(std::span{&light, 1});
    lua_newtable(vm);
    lua_pushliteral(vm, "Spot");
    lua_setfield(vm, -2, "kind");
    REQUIRE_FALSE(readStruct(vm, -1, reflection::kLightInfo, bytes));
    REQUIRE(light.kind == LightKind::Spot);
    lua_pop(vm, 1);

    lua_newtable(vm);
    lua_pushlstring(vm, "Sun\0x", 5);
    lua_setfield(vm, -2, "kind");
    CHECK(readStruct(vm, -1, reflection::kLightInfo, bytes).has_value());
    CHECK(light.kind == LightKind::Spot);
    lua_pop(vm, 1);

    lua_newtable(vm);
    lua_pushlstring(vm, "kind\0x", 6);
    lua_pushliteral(vm, "Sun");
    lua_rawset(vm, -3);
    CHECK(readStruct(vm, -1, reflection::kLightInfo, bytes).has_value());
    CHECK(light.kind == LightKind::Spot);
}

TEST_CASE("SetScript validates names and sources and is journaled") {
    World world = makeWorld();
    CHECK_FALSE(world.apply(SetScript{.name = "a b", .source = "function tick() end"}));
    CHECK_FALSE(world.apply(SetScript{.name = "x", .source = "function tick( end"}));
    CHECK_FALSE(world.apply(SetScript{.name = "x", .source = ""})); // Not loaded.
    CHECK_FALSE(
        world.apply(SetScript{.name = "x", .source = std::string(kMaxScriptBytes + 1, ' ')}));
    load(world, "x", "function tick() end");
    load(world, "x", ""); // Unload.
    CHECK(world.scripts().empty());
    CHECK(world.journal().size() == 2);
}

TEST_CASE("scripts install, replace and unload one at a time in any name order") {
    World world = makeWorld();
    const auto writer = [](int value) {
        return std::format("function tick(self) kagami.set(self, \"ScriptState\", {{ values = {{ "
                           "{}, 0, 0, 0, 0, 0, 0, 0 }} }}) end",
                           value);
    };
    for (const auto& [name, value] : {std::pair{"m", 1}, std::pair{"c", 2}, std::pair{"x", 3}}) {
        load(world, name, writer(value));
    }
    const Entity m = spawnScripted(world, "m");
    const Entity c = spawnScripted(world, "c");
    const Entity x = spawnScripted(world, "x");
    auto restored = World::create(world.snapshot());
    REQUIRE(restored.has_value());
    restored->tick();
    CHECK(restored->scriptErrors().empty());
    world.tick();
    CHECK(restored->stateHash() == world.stateHash());
    CHECK(stateOf(world, m).values[0] == 1.0);
    CHECK(stateOf(world, c).values[0] == 2.0);
    CHECK(stateOf(world, x).values[0] == 3.0);

    load(world, "c", writer(20));
    CHECK_FALSE(world.apply(SetScript{.name = "m", .source = "function tick(self"})); // Keeps m.
    REQUIRE(world.apply(SetScript{.name = "x", .source = ""}));
    load(world, "a", writer(4)); // Sorts before every loaded name.
    world.tick();
    CHECK(stateOf(world, m).values[0] == 1.0);
    CHECK(stateOf(world, c).values[0] == 20.0);
    REQUIRE(world.scriptErrors().size() == 1);
    CHECK(world.scriptErrors()[0].entity == x);
    CHECK(world.scriptErrors()[0].message.contains("no script named 'x'"));
}

TEST_CASE("rollback restores scripts and script-driven state; replay reproduces them") {
    auto jobs = JobSystem::create({.workerCount = 2});
    REQUIRE(jobs.has_value());
    auto created = World::create(Registry{}, jobs->get());
    REQUIRE(created.has_value());
    created->setJournaling(true);
    World world = std::move(*created);
    load(world, "counter", std::string(kCounter));
    spawnScripted(world, "counter");
    for (int i = 0; i < 3; ++i) {
        world.tick();
    }
    const Snapshot start = world.snapshot();
    const std::size_t journalStart = world.journal().size();
    const std::uint64_t before = world.stateHash();

    REQUIRE(world.begin());
    load(world, "counter", "function tick(self) end");
    load(world, "extra", "function tick(self) end");
    REQUIRE(world.rollback());
    CHECK(world.stateHash() == before);
    CHECK(world.scripts().size() == 1);

    // Record: a hot reload, a second scripted entity and 120 ticks.
    std::vector<std::uint64_t> recorded;
    for (int i = 0; i < 120; ++i) {
        if (i == 30) {
            load(world, "counter", std::string(kCounter) + "\n-- reloaded\n");
        }
        if (i == 60) {
            spawnScripted(world, "counter", Transform{.position = {1.0, 0.0, 0.0}});
        }
        world.tick();
        recorded.push_back(world.stateHash());
    }
    const std::vector<JournalEntry> journal(
        world.journal().begin() + static_cast<std::ptrdiff_t>(journalStart), world.journal().end());
    const Session session{.start = start, .journal = journal, .hashes = recorded};
    const auto read = readSession(writeSession(session));
    REQUIRE(read.has_value());
    for (int run = 0; run < 3; ++run) {
        const auto replayed = World::replay(read->start, read->journal, recorded.size(),
                                            run == 1 ? jobs->get() : nullptr);
        REQUIRE(replayed.has_value());
        CHECK(*replayed == recorded);
    }
}

TEST_CASE("cloned chunks isolate top-level tables and retry after collection on OOM") {
    World world = makeWorld();
    // Top-level local tables and globals must be freshly created for every entity and tick.
    load(world, "isolated", R"(
local state = { n = 0 }
shared_global = (shared_global or 0) + 1
function tick(self)
    state.n = state.n + 1
    kagami.set(self, "ScriptState", { values = { state.n, shared_global, 0, 0, 0, 0, 0, 0 } })
end
)");
    const Entity first = spawnScripted(world, "isolated");
    const Entity second = spawnScripted(world, "isolated");
    world.tick();
    world.tick();
    CHECK(world.scriptErrors().empty());
    CHECK(stateOf(world, first).values[0] == 1.0);
    CHECK(stateOf(world, first).values[1] == 1.0);
    CHECK(stateOf(world, second).values[0] == 1.0);
    CHECK(stateOf(world, second).values[1] == 1.0);

    // Uncollected garbage below the GC threshold must not cause the next handler to OOM, even
    // when the second handler probes allocation inside pcall.
    World memWorld = makeWorld();
    load(memWorld, "litter", R"(
function tick(self)
    local t = {}
    for i = 1, 12 do t[i] = buffer.create(1048576) end
    kagami.set(self, "ScriptState", { values = { #t, 0, 0, 0, 0, 0, 0, 0 } })
end
)");
    load(memWorld, "big_direct", R"(
function tick(self)
    local t = {}
    for i = 1, 54 do t[i] = buffer.create(1048576) end
    kagami.set(self, "ScriptState", { values = { #t, 0, 0, 0, 0, 0, 0, 0 } })
end
)");
    load(memWorld, "big_pcall", R"(
function tick(self)
    local ok = pcall(function()
        local t = {}
        for i = 1, 54 do t[i] = buffer.create(1048576) end
    end)
    kagami.set(self, "ScriptState", { values = { ok and 1 or 0, 0, 0, 0, 0, 0, 0, 0 } })
end
)");
    const Entity litter1 = spawnScripted(memWorld, "litter");
    const Entity direct = spawnScripted(memWorld, "big_direct");
    const Entity litter2 = spawnScripted(memWorld, "litter");
    const Entity guarded = spawnScripted(memWorld, "big_pcall");
    memWorld.tick();
    CHECK(memWorld.scriptErrors().empty());
    CHECK(stateOf(memWorld, litter1).values[0] == 12.0);
    CHECK(stateOf(memWorld, direct).values[0] == 54.0);
    CHECK(stateOf(memWorld, litter2).values[0] == 12.0);
    CHECK(stateOf(memWorld, guarded).values[0] == 1.0);
}

} // namespace
} // namespace kagami::runtime
