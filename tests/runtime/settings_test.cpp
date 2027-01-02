// SPDX-License-Identifier: Apache-2.0
// Settings of the player (docs/shipping.md §3): bindings as text, rebinding, and the file.
#include "scratch_dir.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/runtime/actions.hpp>
#include <kagami/runtime/settings.hpp>

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace platform = kagami::platform;
using namespace kagami::runtime;
using platform::GamepadAxis;
using platform::GamepadButton;
using platform::KeyCode;

namespace {

ActionMap defaults() {
    auto map = ActionMap::create({
        {.name = "move",
         .kind = ActionKind::Stick,
         .bindings = {KeyStickBinding{}, GamepadStickBinding{}}},
        {.name = "turn",
         .kind = ActionKind::Axis,
         .bindings = {KeyAxisBinding{.negative = KeyCode::Q, .positive = KeyCode::R}}},
        {.name = "jump",
         .bindings = {KeyBinding{KeyCode::Space}, GamepadButtonBinding{GamepadButton::South}}},
        {.name = "run",
         .bindings = {KeyBinding{KeyCode::LeftShift},
                      GamepadAxisBinding{GamepadAxis::RightTrigger}}},
        {.name = "use"},
    });
    REQUIRE(map.has_value());
    return std::move(*map);
}

platform::WindowEvent key(KeyCode code, bool down = true, std::uint64_t t = 1) {
    return {t, platform::KeyEvent{.key = code, .pressed = down}};
}
platform::GamepadEvent pad(GamepadButton button) {
    return {1, platform::GamepadButtonEvent{.id = 1, .button = button, .pressed = true}};
}
platform::GamepadEvent axis(GamepadAxis which, float value) {
    return {1, platform::GamepadAxisEvent{.id = 1, .axis = which, .value = value}};
}

std::vector<std::string> texts(const ActionMap& map, std::string_view action) {
    std::vector<std::string> out;
    const auto index = map.find(action);
    REQUIRE(index.has_value());
    for (const Binding& binding : map.actions()[index.value_or(0)].bindings) {
        out.push_back(bindingText(binding));
    }
    return out;
}

using Texts = std::vector<std::string>;

} // namespace

TEST_CASE("every binding is a text that reads back") {
    std::vector<Binding> all{
        KeyAxisBinding{KeyCode::Q, KeyCode::Unknown}, GamepadStickBinding{GamepadStick::Right},
        KeyStickBinding{}, MouseMotionBinding{.scale = 0.1F}, MouseMotionBinding{.scale = -3e-5F}};
    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(KeyCode::Count); ++i) {
        all.emplace_back(KeyBinding{static_cast<KeyCode>(i)});
    }
    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(GamepadButton::Count); ++i) {
        all.emplace_back(GamepadButtonBinding{static_cast<GamepadButton>(i)});
    }
    for (std::uint8_t i = 0; i < static_cast<std::uint8_t>(GamepadAxis::Count); ++i) {
        all.emplace_back(GamepadAxisBinding{static_cast<GamepadAxis>(i)});
    }
    for (std::uint8_t i = 0; i <= static_cast<std::uint8_t>(platform::MouseButton::Other); ++i) {
        all.emplace_back(MouseButtonBinding{static_cast<platform::MouseButton>(i)});
    }
    for (const Binding& binding : all) {
        const std::string text = bindingText(binding);
        CAPTURE(text);
        const auto parsed = parseBinding(text);
        REQUIRE(parsed.has_value());
        CHECK((*parsed == binding));
    }
    CHECK(bindingText(KeyBinding{KeyCode::PageUp}) == "key:page_up");
    CHECK(bindingText(KeyBinding{KeyCode::Digit7}) == "key:7");
    CHECK(bindingText(KeyBinding{KeyCode::F12}) == "key:f12");
    CHECK(bindingText(GamepadButtonBinding{GamepadButton::Touchpad}) == "pad:touchpad");
    CHECK(bindingText(KeyStickBinding{}) == "keys:w,s,a,d");
    for (const char* wrong : {"", "key", "key:", "key:W", "keys:w,s,a", "keys:w,s,a,d,e",
                              "key_axis:q", "pad:a", "mouse_motion:", "mouse_motion:1x", "x:1"}) {
        CAPTURE(wrong);
        CHECK_FALSE(parseBinding(wrong).has_value());
    }
}

TEST_CASE("other bindings leave the slots and the action state alone") {
    const ActionMap map = defaults();
    const auto changed = map.with("jump", {KeyBinding{KeyCode::J}});
    REQUIRE(changed.has_value());
    for (std::size_t i = 0; i < map.actions().size(); ++i) {
        CHECK(changed->slot(i).index == map.slot(i).index);
    }
    // What a replay holds is the action state: the same for either key.
    ActionMapper before(map);
    ActionMapper after(*changed);
    before.push(key(KeyCode::Space));
    after.push(key(KeyCode::J));
    const ActionState state = before.sample(10);
    CHECK(state.pressed != 0);
    CHECK((after.sample(10) == state));

    const BindingOverrides overrides = changedBindings(*changed, map);
    CHECK(overrides.size() == 1);
    CHECK(texts(withOverrides(map, overrides), "jump") == Texts{"key:j"});
    CHECK_FALSE(map.with("fly", {}).has_value());
    CHECK_FALSE(map.with("jump", {KeyStickBinding{}}).has_value());
    // What does not fit is left out, the rest counts.
    const ActionMap mixed = withOverrides(map, {{"fly", {KeyBinding{KeyCode::F}}},
                                                {"jump", {KeyStickBinding{}}},
                                                {"use", {KeyBinding{KeyCode::E}}}});
    CHECK(texts(mixed, "jump") == Texts{"key:space", "pad:south"});
    CHECK(texts(mixed, "use") == Texts{"key:e"});
}

TEST_CASE("a capture takes the next press as the binding") {
    ActionMapper mapper(defaults());
    const auto place = [&](std::string_view action, InputDevice device, std::size_t part = 0) {
        return BindingPlace{
            .action = mapper.map().find(action).value_or(99), .device = device, .part = part};
    };
    const auto outcome = [&] {
        const auto taken = mapper.takeCaptureOutcome();
        REQUIRE(taken.has_value());
        CHECK_FALSE(mapper.capturing());
        return taken.value_or(CaptureOutcome{});
    };
    CHECK_FALSE(mapper.capture(key(KeyCode::K))); // Nobody asked.

    REQUIRE(mapper.startCapture(place("jump", InputDevice::KeyboardMouse)).has_value());
    CHECK_FALSE(mapper.capture(key(KeyCode::Enter, false))); // The release of what started it.
    CHECK(mapper.capture(pad(GamepadButton::East)));         // Not the device that was asked for.
    CHECK(mapper.capturing());
    CHECK(mapper.capture(key(KeyCode::K)));
    CHECK(outcome().takenFrom.empty());
    CHECK(texts(mapper.map(), "jump") == Texts{"key:k", "pad:south"});
    CHECK(mapper.sample(10).pressed == 0); // The press was not one for the game.

    // A key that is part of a stick is missing there afterwards.
    REQUIRE(mapper.startCapture(place("jump", InputDevice::KeyboardMouse)).has_value());
    CHECK(mapper.capture(key(KeyCode::W)));
    CHECK((outcome().takenFrom == std::vector<std::size_t>{0}));
    CHECK(texts(mapper.map(), "move") == Texts{"keys:none,s,a,d", "pad_stick:left"});

    // One key of the stick, and a swap within it.
    REQUIRE(mapper.startCapture(place("move", InputDevice::KeyboardMouse)).has_value());
    CHECK(mapper.capture(key(KeyCode::S)));
    CHECK(outcome().takenFrom.empty());
    CHECK(texts(mapper.map(), "move") == Texts{"keys:s,none,a,d", "pad_stick:left"});

    REQUIRE(mapper.startCapture(place("turn", InputDevice::KeyboardMouse, 1)).has_value());
    CHECK(mapper.capture({1, platform::MouseButtonEvent{.pressed = true}})); // Only keys fit.
    CHECK(mapper.capturing());
    CHECK(mapper.capture(key(KeyCode::W)));
    CHECK((outcome().takenFrom == std::vector<std::size_t>{2}));
    CHECK(texts(mapper.map(), "turn") == Texts{"key_axis:q,w"});
    CHECK(texts(mapper.map(), "jump") == Texts{"pad:south"}); // It lost its key.

    // A trigger for an action without any binding of a gamepad, and Escape.
    REQUIRE(mapper.startCapture(place("use", InputDevice::Gamepad)).has_value());
    CHECK_FALSE(mapper.capture(axis(GamepadAxis::LeftX, 1.0F)));
    CHECK_FALSE(mapper.capture(axis(GamepadAxis::RightTrigger, 0.3F)));
    CHECK(mapper.capture(axis(GamepadAxis::RightTrigger, 0.7F)));
    CHECK((outcome().takenFrom == std::vector<std::size_t>{3}));
    CHECK(texts(mapper.map(), "use") == Texts{"pad_axis:right_trigger"});
    REQUIRE(mapper.startCapture(place("use", InputDevice::Gamepad)).has_value());
    CHECK(mapper.capture(key(KeyCode::Escape)));
    CHECK(outcome().cancelled);
    CHECK_FALSE(mapper.takeCaptureOutcome().has_value());

    CHECK_FALSE(mapper.startCapture(place("move", InputDevice::Gamepad)).has_value());
    CHECK_FALSE(mapper.startCapture(place("jump", InputDevice::Gamepad, 1)).has_value());
    CHECK_FALSE(mapper.startCapture(place("fly", InputDevice::Gamepad)).has_value());

    // Back to the defaults. A held action that loses its key is released.
    mapper.push(key(KeyCode::LeftShift, true, 20));
    CHECK(mapper.sample(30).held != 0);
    const auto unbound = mapper.map().with("run", {});
    REQUIRE(unbound.has_value());
    mapper.setMap(*unbound);
    const ActionState state = mapper.sample(40);
    CHECK(state.held == 0);
    CHECK(state.released != 0);
    mapper.setMap(defaults());
    CHECK(changedBindings(mapper.map(), defaults()).empty());
}

namespace {

Settings unusual() {
    return {.fullscreen = false,
            .windowSize = {1920, 1001},
            .hdr = false,
            .paperWhiteNits = 180.5F,
            .vsync = false,
            .frameGeneration = true,
            .quality = kagami::renderer::QualityTier::Low,
            .renderScale = 0.7F,
            .frameRate = 120.0F,
            .upscaler = kagami::renderer::Upscaler::DlssRr,
            .volumes = {.master = 0.9F, .music = 0.0F, .effects = 0.3F, .voice = 1.0F},
            .locale = "zh-Hans",
            .values = {{R"(brightness "x")", 0.1}, {"count", 3.0}},
            .bindings = {{"jump", {KeyBinding{KeyCode::J}}}, {"use", {}}}};
}

} // namespace

TEST_CASE("settings survive the round trip") {
    for (const Settings& settings : {Settings{}, unusual()}) {
        const std::string text = settingsJson(settings);
        CAPTURE(text);
        const auto read = parseSettings(text);
        REQUIRE(read.has_value());
        CHECK((*read == settings));
    }
}

TEST_CASE("a wrong field falls back alone") {
    const std::string good = settingsJson(unusual());
    struct Case {
        std::string_view from, to;
        void (*expect)(Settings&); ///< Sets the default of the field.
    };
    const std::array cases{
        Case{R"("fullscreen": false)", R"("fullscreen": 1)",
             [](Settings& s) { s.fullscreen = true; }},
        Case{"1001", "-3", [](Settings& s) { s.windowSize = {1280, 720}; }},
        Case{"180.5", "1e9", [](Settings& s) { s.paperWhiteNits = 203.0F; }},
        Case{R"("low")", R"("lowest")",
             [](Settings& s) { s.quality = kagami::renderer::QualityTier::High; }},
        Case{R"("dlss-rr")", R"("dlss-9")",
             [](Settings& s) { s.upscaler = kagami::renderer::Upscaler::Oidn; }},
        Case{R"("render_scale": 0.7)", R"("render_scale": "0.7")",
             [](Settings& s) { s.renderScale = 1.0F; }},
        Case{R"("music": 0.0)", R"("music": 1.5)", [](Settings& s) { s.volumes.music = 1.0F; }},
        Case{R"("zh-Hans")", "null", [](Settings& s) { s.locale.clear(); }},
        Case{"3.0", "[]", [](Settings& s) { s.values.erase("count"); }},
        Case{"key:j", "key:jj", [](Settings& s) { s.bindings.erase("jump"); }},
        Case{R"("vsync": false)", R"("unknown": false)", [](Settings& s) { s.vsync = true; }},
    };
    for (const Case& c : cases) {
        CAPTURE(c.to);
        std::string text = good;
        const std::size_t at = text.find(c.from);
        REQUIRE(at != std::string::npos);
        text.replace(at, c.from.size(), c.to);
        const auto read = parseSettings(text);
        REQUIRE(read.has_value());
        Settings expected = unusual();
        c.expect(expected);
        CHECK((*read == expected));
    }
    CHECK((parseSettings(R"({"version": 1})").value_or(unusual()) == Settings{}));
    CHECK((parseSettings(R"({"version": 1, "display": 3})").value_or(unusual()) == Settings{}));
    for (const char* wrong : {"", "[]", "{}", R"({"version": 2})", R"({"version": "1"})"}) {
        CAPTURE(wrong);
        CHECK_FALSE(parseSettings(wrong).has_value());
    }
}

TEST_CASE("a file that cannot be used is put aside") {
    const kagami::test::ScratchDir scratch("settings-test");
    const auto path = scratch.path() / "settings.json";
    const auto aside = scratch.path() / "settings.bad.json";
    CHECK((loadSettings(path) == Settings{})); // The first start.
    CHECK_FALSE(std::filesystem::exists(aside));

    REQUIRE(saveSettings(path, unusual()).has_value());
    CHECK((loadSettings(path) == unusual()));

    const std::string_view cut = R"({"version": 1, "display")";
    REQUIRE(platform::writeFileAtomic(path, std::as_bytes(std::span(cut))).has_value());
    CHECK((loadSettings(path) == Settings{}));
    CHECK(std::filesystem::exists(aside));
    CHECK_FALSE(std::filesystem::exists(path));
}
