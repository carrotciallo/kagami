// SPDX-License-Identifier: Apache-2.0
#include "ui_font_fixture.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/ui_runtime.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

constexpr std::string_view kMenu = R"({
  "defaultLocale":"en",
  "locales":{
    "en":{"start":"Play","hint":"Choose"},
    "zh":{"start":"Start in Chinese"}
  },
  "root":{"kind":"box","id":"root","children":[
    {"kind":"button","id":"go","textKey":"start","height":20},
    {"kind":"slider","id":"speed","height":20},
    {"kind":"slider","id":"scriptValue","height":20},
    {"kind":"text","id":"label"},
    {"kind":"text","id":"count"},
    {"kind":"text","id":"hint","textKey":"hint"},
    {"kind":"text","id":"missing","textKey":"not.translated"}
  ]},
  "bindings":[
    {"node":"speed","property":"value","source":"ecs","entity":"menu","key":"Spin.radiansPerSecond"},
    {"node":"scriptValue","property":"value","source":"luau","entity":"menu","key":"1"},
    {"node":"label","property":"text","source":"ecs","entity":"menu","key":"Name.value"},
    {"node":"count","property":"text","source":"luau","entity":"menu","key":"3"},
    {"node":"count","property":"shown","source":"luau","entity":"menu","key":"3"}
  ],
  "dispatch":[
    {"node":"go","event":"activate","action":"start"},
    {"node":"go","event":"activate","script":"menu.confirm"}
  ]
})";

ActionMapper makeMapper() {
    auto map = ActionMap::create({
        {.name = "start", .kind = ActionKind::Button},
        {.name = "fire",
         .kind = ActionKind::Button,
         .bindings = {MouseButtonBinding{platform::MouseButton::Left}}},
    });
    REQUIRE(map.has_value());
    return ActionMapper(std::move(*map));
}

World makeWorld(JobSystem* jobs = nullptr) {
    auto world = World::create(Registry{}, jobs);
    REQUIRE(world.has_value());
    world->setJournaling(true);
    const auto loaded = world->apply(SetScript{.name = "test_menu", .source = R"(
function tick(self) end
function confirm(self)
    local s = kagami.get(self, "ScriptState")
    s.values[2] = s.values[2] + 1
    kagami.set(self, "ScriptState", s)
end
)"});
    REQUIRE(loaded.has_value());
    Script script{};
    std::memcpy(script.name.data(), "test_menu", sizeof("test_menu"));
    const auto spawned = world->apply(SpawnEntity{
        .name = "menu",
        .spin = Spin{.radiansPerSecond = 0.25F},
        .script = script,
        .scriptState = ScriptState{},
    });
    REQUIRE(spawned.has_value());
    return std::move(*world);
}

void click(UiRuntime& ui, ActionMapper& mapper, std::string_view node, std::uint64_t at) {
    const auto rect = ui.tree().rect(ui.tree().find(node));
    REQUIRE(rect.has_value());
    const auto bounds = rect.value_or(render_2d::UiRect{});
    ui.push(mapper,
            platform::WindowEvent{at, platform::MouseMoveEvent{bounds.x + (bounds.width / 2.0),
                                                               bounds.y + (bounds.height / 2.0)}});
    CHECK(ui.push(mapper, platform::WindowEvent{at + 1, platform::MouseButtonEvent{
                                                            platform::MouseButton::Left, true}}));
    CHECK(ui.push(mapper, platform::WindowEvent{at + 2, platform::MouseButtonEvent{
                                                            platform::MouseButton::Left, false}}));
}

Session recordUi(platform::ResizeEvent viewport, JobSystem* jobs) {
    auto world = makeWorld(jobs);
    auto mapper = makeMapper();
    const UiFonts fonts;
    auto ui = UiRuntime::load(kMenu, fonts, mapper.map());
    REQUIRE(ui.has_value());
    REQUIRE(ui->syncBindings(world).has_value());
    ui->push(mapper, platform::WindowEvent{1, viewport});
    Session session{.start = world.snapshot()};
    const auto journalStart = world.journal().size();
    click(*ui, mapper, "go", 12);
    click(*ui, mapper, "speed", 22);
    click(*ui, mapper, "scriptValue", 32);
    for (const std::uint64_t end : {10U, 20U, 30U, 40U, 50U}) {
        const auto input = ui->applyInput(world, mapper, end);
        INFO((input ? std::string{} : input.error().message));
        REQUIRE(input.has_value());
        CHECK_FALSE(pressed(world.actions(), mapper.map().slot(1)));
        CHECK_FALSE(held(world.actions(), mapper.map().slot(1)));
        CHECK(pressed(world.actions(), mapper.map().slot(0)) == (end == 20U));
        world.tick();
        session.hashes.push_back(world.stateHash());
    }
    for (std::size_t i = journalStart; i < world.journal().size(); ++i) {
        session.journal.push_back(world.journal()[i]);
    }
    REQUIRE(world.readUiValue(UiBindingSource::Ecs, "menu", "Spin.radiansPerSecond").has_value());
    CHECK(std::get<float>(
              *world.readUiValue(UiBindingSource::Ecs, "menu", "Spin.radiansPerSecond")) == 0.5F);
    CHECK(std::get<float>(*world.readUiValue(UiBindingSource::Luau, "menu", "1")) == 0.5F);
    CHECK(std::get<float>(*world.readUiValue(UiBindingSource::Luau, "menu", "2")) == 1.0F);
    return session;
}

} // namespace

TEST_CASE("a capture gets the keys that the UI would keep") {
    auto mapper = makeMapper();
    const UiFonts fonts;
    auto ui = UiRuntime::load(kMenu, fonts, mapper.map());
    REQUIRE(ui.has_value());
    ui->layout({400, 300, 1.0});
    const platform::WindowEvent tab{
        1, platform::KeyEvent{.key = platform::KeyCode::Tab, .pressed = true}};
    CHECK(ui->push(mapper, tab));
    const auto focus = ui->tree().focused();
    const auto fire = mapper.map().find("fire");
    REQUIRE(fire.has_value());
    REQUIRE(mapper.startCapture({.action = fire.value_or(0)}).has_value());
    CHECK(ui->push(mapper, tab));
    CHECK_FALSE(mapper.capturing());
    CHECK((ui->tree().focused() == focus));
    CHECK((mapper.map().actions()[fire.value_or(0)].bindings ==
           std::vector<Binding>{KeyBinding{platform::KeyCode::Tab}}));
}

TEST_CASE("UI model refresh and locale changes only affect display") {
    auto world = makeWorld();
    auto mapper = makeMapper();
    const UiFonts fonts;
    auto ui = UiRuntime::load(kMenu, fonts, mapper.map());
    REQUIRE(ui.has_value());
    const auto get = [&](std::string_view id) { return ui->tree().describe(ui->tree().find(id)); };
    REQUIRE(ui->syncBindings(world).has_value());
    CHECK(get("speed")->value == 0.25F);
    CHECK(get("label")->text == "menu");
    CHECK(get("go")->text == "Play");
    ui->setLocale("zh");
    CHECK(get("go")->text == "Start in Chinese");
    CHECK(get("hint")->text == "Choose");
    CHECK(get("missing")->text == "not.translated");
    ui->setLocale("unavailable");
    CHECK(get("go")->text == "Play");
    ui->setLocale("zh-CN");
    CHECK(get("go")->text == "Start in Chinese");
    ui->setLocale("en");
    REQUIRE(world.writeUiValue(UiBindingSource::Ecs, "menu", "Spin.radiansPerSecond", 0.75F)
                .has_value());
    REQUIRE(ui->syncBindings(world).has_value());
    CHECK(get("speed")->value == 0.75F);
    CHECK_FALSE(get("count")->shown);
    REQUIRE(world.writeUiValue(UiBindingSource::Luau, "menu", "3", 2.0F).has_value());
    REQUIRE(ui->syncBindings(world).has_value());
    CHECK(get("count")->shown);
    CHECK(get("count")->text == "2");
    const auto journalSize = world.journal().size();
    REQUIRE(ui->applyInput(world, mapper, 10).has_value());
    CHECK(world.journal().size() == journalSize);
}

TEST_CASE("the application answers its bindings at once, and the journal has none of them") {
    constexpr std::string_view kSettings = R"({
  "defaultLocale":"en",
  "locales":{"en":{"on":"On"}},
  "root":{"kind":"box","id":"root","children":[
    {"kind":"slider","id":"volume","height":20},
    {"kind":"text","id":"page","height":20},
    {"kind":"button","id":"back","height":20}
  ]},
  "bindings":[
    {"node":"volume","property":"value","source":"app","key":"volume"},
    {"node":"page","property":"shown","source":"app","key":"settings"},
    {"node":"page","property":"text","source":"app","key":"name"}
  ],
  "dispatch":[
    {"node":"back","event":"activate","app":"back"},
    {"node":"back","event":"activate","action":"start"}
  ]
})";
    auto world = makeWorld();
    world.setPaused(true);
    auto mapper = makeMapper();
    const UiFonts fonts;
    auto ui = UiRuntime::load(kSettings, fonts, mapper.map());
    REQUIRE(ui.has_value());
    CHECK_FALSE(ui->syncBindings(world).has_value()); // Nobody answers yet.
    float volume = 0.25F;
    std::vector<std::string> calls;
    ui->setApp({.read = [&](std::string_view key) -> UiValue {
                    if (key == "volume") {
                        return volume;
                    }
                    return key == "settings" ? UiValue{true} : UiValue{ui->text("on")};
                },
                .write =
                    [&](std::string_view key, const UiValue& value) {
                        CHECK(key == "volume");
                        volume = std::get<float>(value);
                    },
                .call = [&](std::string_view name) { calls.emplace_back(name); }});
    REQUIRE(ui->syncBindings(world).has_value());
    const auto get = [&](std::string_view id) { return ui->tree().describe(ui->tree().find(id)); };
    CHECK(get("volume")->value == 0.25F);
    CHECK(get("page")->shown);
    CHECK(get("page")->text == "On");
    CHECK(ui->text("nothing") == "nothing");

    ui->layout({400, 300, 1.0});
    const auto journalSize = world.journal().size();
    click(*ui, mapper, "volume", 1);
    CHECK(volume == 0.5F);
    click(*ui, mapper, "back", 4);
    CHECK(calls == std::vector<std::string>{"back"});
    CHECK(world.journal().size() == journalSize);
    // The action of the same button still waits for its tick.
    REQUIRE(ui->applyInput(world, mapper, 10).has_value());
    CHECK(pressed(world.actions(), mapper.map().slot(0)));
    CHECK(calls.size() == 1);
    CHECK(volume == 0.5F);
    CHECK_FALSE(world.readUiValue(UiBindingSource::App, "", "volume").has_value());
    CHECK_FALSE(world.writeUiValue(UiBindingSource::App, "", "volume", 1.0F).has_value());
}

TEST_CASE("UI rejects an unresolved action name before creating a tree") {
    const UiFonts fonts;
    const auto map = ActionMap::create({});
    REQUIRE(map.has_value());
    const auto ui = UiRuntime::load(kMenu, fonts, *map);
    REQUIRE_FALSE(ui.has_value());
    CHECK(ui.error().message.starts_with("$.dispatch[0]"));
}

TEST_CASE("UI handler failure keeps the other dispatches and the sampled action state") {
    constexpr std::string_view kBroken = R"({
  "defaultLocale":"en",
  "locales":{"en":{}},
  "root":{"kind":"box","id":"root","children":[
    {"kind":"button","id":"go","height":20}
  ]},
  "dispatch":[
    {"node":"go","event":"activate","script":"menu.missing"},
    {"node":"go","event":"activate","action":"start"}
  ]
})";
    auto world = makeWorld();
    auto mapper = makeMapper();
    const UiFonts fonts;
    auto ui = UiRuntime::load(kBroken, fonts, mapper.map());
    REQUIRE(ui.has_value());
    ui->push(mapper, platform::WindowEvent{1, platform::ResizeEvent{320, 240, 1.0}});
    click(*ui, mapper, "go", 12);
    const auto input = ui->applyInput(world, mapper, 20);
    CHECK_FALSE(input.has_value());
    CHECK(pressed(world.actions(), mapper.map().slot(0)));
}

TEST_CASE("a failing HUD binding keeps updating later bindings and returns the first error") {
    constexpr std::string_view kPartial = R"({
  "defaultLocale":"en",
  "locales":{"en":{}},
  "root":{"kind":"box","id":"root","children":[
    {"kind":"slider","id":"missing","height":20},
    {"kind":"slider","id":"wrongType","height":20},
    {"kind":"slider","id":"speed","height":20},
    {"kind":"text","id":"label"}
  ]},
  "bindings":[
    {"node":"missing","property":"value","source":"ecs","entity":"ghost","key":"Spin.radiansPerSecond"},
    {"node":"wrongType","property":"value","source":"ecs","entity":"menu","key":"Name.value"},
    {"node":"speed","property":"value","source":"ecs","entity":"menu","key":"Spin.radiansPerSecond"},
    {"node":"label","property":"text","source":"ecs","entity":"menu","key":"Name.value"}
  ]
})";
    const auto world = makeWorld();
    const auto mapper = makeMapper();
    const UiFonts fonts;
    auto ui = UiRuntime::load(kPartial, fonts, mapper.map());
    REQUIRE(ui.has_value());
    const auto synced = ui->syncBindings(world);
    REQUIRE_FALSE(synced.has_value());
    CHECK(synced.error().message.contains("ghost"));
    const auto get = [&](std::string_view id) { return ui->tree().describe(ui->tree().find(id)); };
    CHECK(get("speed")->value == 0.25F);
    CHECK(get("label")->text == "menu");
}

TEST_CASE("UI commands and replay hashes match across sizes and scales" *
          doctest::test_suite("ui-replay")) {
    const auto jobs = JobSystem::create({.workerCount = 2});
    REQUIRE(jobs.has_value());
    const auto small = recordUi({320, 240, 1.0}, jobs->get());
    const auto large = recordUi({800, 600, 1.5}, jobs->get());
    CHECK(small.hashes == large.hashes);
    const auto bytes = writeSession(small);
    CHECK(bytes == writeSession(large));
    const auto decoded = readSession(bytes);
    REQUIRE(decoded.has_value());
    CHECK(std::ranges::count_if(decoded->journal, [](const auto& entry) {
              return std::holds_alternative<CallUiScript>(entry.command);
          }) == 1);
    CHECK(std::ranges::count_if(decoded->journal, [](const auto& entry) {
              return std::holds_alternative<SetUiValue>(entry.command);
          }) == 2);
    CHECK(std::ranges::count_if(decoded->journal, [](const auto& entry) {
              return std::holds_alternative<SetActionState>(entry.command);
          }) == 2);
    for (int i = 0; i < 3; ++i) {
        const auto hashes =
            World::replay(decoded->start, decoded->journal, decoded->hashes.size(), jobs->get());
        REQUIRE(hashes.has_value());
        CHECK(*hashes == decoded->hashes);
    }
}

TEST_CASE("Typing in a text field stays from gameplay, and held keys still release") {
    constexpr std::string_view kForm = R"({
  "defaultLocale":"en",
  "locales":{"en":{}},
  "root":{"kind":"box","id":"root","children":[
    {"kind":"text_field","id":"name","width":100,"height":20},
    {"kind":"button","id":"ok","width":100,"height":20}
  ]}
})";
    using platform::KeyCode;
    auto world = makeWorld();
    auto map =
        ActionMap::create({{.name = "forward",
                            .kind = ActionKind::Button,
                            .bindings = {KeyBinding{KeyCode::W}, KeyBinding{KeyCode::LeftShift}}}});
    REQUIRE(map.has_value());
    ActionMapper mapper(std::move(*map));
    const UiFonts fonts;
    auto ui = UiRuntime::load(kForm, fonts, mapper.map());
    REQUIRE(ui.has_value());
    std::uint64_t now = 1;
    ui->push(mapper, platform::WindowEvent{now, platform::ResizeEvent{320, 240, 1.0}});
    const auto key = [&](KeyCode code, bool down) {
        return ui->push(
            mapper, platform::WindowEvent{++now, platform::KeyEvent{.key = code, .pressed = down}});
    };
    const auto forward = [&] {
        now += 10;
        REQUIRE(ui->applyInput(world, mapper, now).has_value());
        return held(world.actions(), mapper.map().slot(0));
    };

    CHECK_FALSE(key(KeyCode::W, true));
    CHECK(forward());
    click(*ui, mapper, "name", now + 1);
    now += 10;
    CHECK_FALSE(key(KeyCode::W, false)); // Pressed before the field had the focus.
    CHECK_FALSE(forward());

    CHECK(key(KeyCode::W, true));
    CHECK(key(KeyCode::LeftShift, true));
    CHECK_FALSE(forward());
    CHECK(key(KeyCode::LeftShift, false));
    CHECK_FALSE(key(KeyCode::Escape, true));
    CHECK_FALSE(key(KeyCode::F3, true));
    click(*ui, mapper, "ok", now + 1);
    now += 10;
    CHECK(key(KeyCode::W, false)); // Its press went to the field.
    CHECK_FALSE(key(KeyCode::W, true));
    CHECK(forward());
}

TEST_CASE("UI text uses the font chain of the locale and the face of its node") {
    constexpr std::string_view kTitles = R"({
        "defaultLocale":"en",
        "locales":{"en":{"title":"A\u8bad"},"zh":{"title":"A\u8bad"}},
        "root":{"kind":"box","id":"root","children":[
            {"kind":"text","id":"plain","textKey":"title"},
            {"kind":"text","id":"named","textKey":"title","font":"chinese"},
            {"kind":"box","id":"row","width":160,"style":{"direction":"row","maxWidth":160},"children":[
                {"kind":"text","id":"cut","text":"one two three four","overflow":"ellipsis",
                 "width":1,"style":{"grow":1}},
                {"kind":"button","id":"ok","text":"OK","width":100,"height":20}]}
        ]}})";
    const UiFonts fonts = test::cookedFonts();
    const auto map = ActionMap::create({});
    REQUIRE(map.has_value());
    auto ui = UiRuntime::load(kTitles, fonts, *map);
    REQUIRE(ui.has_value());
    const auto fontOf = [&ui](std::string_view id, std::size_t glyph) {
        const auto* text = ui->tree().textLayout(ui->tree().find(id));
        REQUIRE(text != nullptr);
        return text->lines.at(0).glyphs.at(glyph).glyph.font;
    };
    const auto latin = fonts.face("latin");
    const auto chinese = fonts.face("chinese");
    ui->layout({400, 200, 1.0});
    CHECK(fontOf("plain", 0) == latin);
    CHECK(fontOf("plain", 1) == chinese);
    CHECK(fontOf("named", 0) == chinese);
    const auto* cut = ui->tree().textLayout(ui->tree().find("cut"));
    REQUIRE(cut->lines.size() == 1);
    CHECK(cut->lines[0].width <= 60.0F); // What the button leaves.
    CHECK(cut->lines[0].width > 30.0F);
    CHECK(cut->lines[0].endByte < 18);

    ui->setLocale("zh");
    ui->layout({400, 200, 1.0});
    CHECK(fontOf("plain", 0) == chinese);
    ui->setLocale("he"); // No chain of its own.
    ui->layout({400, 200, 1.0});
    CHECK(fontOf("plain", 0) == latin);

    const auto unknown = UiRuntime::load(
        R"({"root":{"kind":"box","id":"root","children":[{"kind":"text","id":"t","font":"bold"}]}})",
        fonts, *map);
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().message.starts_with("$.root.children[0].font:"));
}

TEST_CASE("UI entity resolution distinguishes missing, ambiguous and replacement names") {
    auto created = World::create(Registry{});
    REQUIRE(created.has_value());
    World& world = *created;
    const auto value = [&](std::string_view name) {
        return world.readUiValue(UiBindingSource::Ecs, name, "Spin.radiansPerSecond");
    };
    REQUIRE(world.apply(SpawnEntity{.spin = Spin{.radiansPerSecond = 3.0F}}));
    const auto first =
        world.apply(SpawnEntity{.name = "meter", .spin = Spin{.radiansPerSecond = 1.0F}});
    REQUIRE(first.has_value());
    CHECK(value("meter").value() == UiValue{1.0F});
    REQUIRE_FALSE(value("").has_value());
    CHECK((value("").error().code == ErrorCode::NotFound));
    REQUIRE_FALSE(value("missing").has_value());
    CHECK((value("missing").error().code == ErrorCode::NotFound));
    const auto second = world.apply(SpawnEntity{.name = "meter",
                                                .spin = Spin{.radiansPerSecond = 2.0F},
                                                .virtualCamera = VirtualCamera{.active = 0}});
    REQUIRE(second.has_value());
    const auto ambiguous = value("meter");
    REQUIRE_FALSE(ambiguous.has_value());
    CHECK((ambiguous.error().code == ErrorCode::InvalidArgument));
    CHECK(ambiguous.error().message == "ambiguous UI entity 'meter'");
    REQUIRE(world.apply(RemoveEntity{.entity = first->entity}));
    CHECK(value("meter").value() == UiValue{2.0F});
    REQUIRE(world.apply(RemoveEntity{.entity = second->entity}));
    REQUIRE_FALSE(value("meter").has_value());
    CHECK((value("meter").error().code == ErrorCode::NotFound));
    REQUIRE(world.apply(SpawnEntity{.name = "meter", .spin = Spin{.radiansPerSecond = 4.0F}}));
    CHECK(value("meter").value() == UiValue{4.0F});
}

} // namespace kagami::runtime
