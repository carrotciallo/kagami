// SPDX-License-Identifier: Apache-2.0
// Action-mapped input (docs/input.md): response curves, tick assignment, glyph switching, and
// the action state as world input (journal, hash, rollback, replay sessions).
#include <kagami/runtime/actions.hpp>
#include <kagami/runtime/replay.hpp>
#include <kagami/runtime/world.hpp>

#include <doctest/doctest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace runtime = kagami::runtime;
namespace platform = kagami::platform;
using runtime::ActionDesc;
using runtime::ActionKind;
using runtime::ActionMapper;
using runtime::GlyphSet;

namespace {

runtime::ActionMap testMap() {
    std::vector<ActionDesc> actions;
    actions.push_back(
        ActionDesc{.name = "Move",
                   .kind = ActionKind::Stick,
                   .bindings = {runtime::GamepadStickBinding{}, runtime::KeyStickBinding{},
                                runtime::MouseMotionBinding{.scale = 0.5F}}});
    actions.push_back(ActionDesc{.name = "Jump",
                                 .bindings = {runtime::KeyBinding{platform::KeyCode::Space},
                                              runtime::GamepadButtonBinding{}}});
    actions.push_back(
        ActionDesc{.name = "Fire",
                   .bindings = {runtime::MouseButtonBinding{},
                                runtime::GamepadAxisBinding{platform::GamepadAxis::RightTrigger}},
                   .pressThreshold = 0.6F});
    actions.push_back(ActionDesc{
        .name = "Zoom",
        .kind = ActionKind::Axis,
        .bindings = {runtime::GamepadAxisBinding{platform::GamepadAxis::LeftTrigger},
                     runtime::KeyAxisBinding{platform::KeyCode::Q, platform::KeyCode::E}},
        .response = {.deadzone = 0.1F,
                     .saturation = 0.9F,
                     .curve = runtime::ResponseCurve::Power,
                     .exponent = 2.0F}});
    auto map = runtime::ActionMap::create(std::move(actions));
    REQUIRE(map.has_value());
    return std::move(*map);
}

runtime::ActionSlot slot(const ActionMapper& mapper, std::string_view name) {
    const auto action = mapper.map().find(name);
    REQUIRE(action.has_value());
    return action ? mapper.map().slot(*action) : runtime::ActionSlot{};
}

platform::WindowEvent key(platform::KeyCode code, bool down, std::uint64_t t) {
    return {t, platform::KeyEvent{.key = code, .pressed = down}};
}

platform::GamepadEvent connect(std::uint32_t id, platform::GamepadFamily family, std::uint64_t t) {
    return {t, platform::GamepadConnectedEvent{.id = id, .info = {.family = family}}};
}

platform::GamepadEvent stick(std::uint32_t id, platform::GamepadAxis axis, float value,
                             std::uint64_t t) {
    return {t, platform::GamepadAxisEvent{.id = id, .axis = axis, .value = value}};
}

platform::GamepadEvent button(std::uint32_t id, platform::GamepadButton b, bool down,
                              std::uint64_t t) {
    return {t, platform::GamepadButtonEvent{.id = id, .button = b, .pressed = down}};
}

} // namespace

TEST_CASE("deadzone and response curves") {
    const runtime::AxisResponse linear{.deadzone = 0.15F, .saturation = 0.95F};
    CHECK(runtime::applyResponse(0.1F, linear) == 0.0F);
    CHECK(runtime::applyResponse(0.15F, linear) == 0.0F);
    CHECK(runtime::applyResponse(0.55F, linear) == doctest::Approx(0.5));
    CHECK(runtime::applyResponse(-0.55F, linear) == doctest::Approx(-0.5));
    CHECK(runtime::applyResponse(0.95F, linear) == 1.0F);
    CHECK(runtime::applyResponse(1.5F, linear) == 1.0F);
    CHECK(runtime::applyResponse(std::numeric_limits<float>::quiet_NaN(), linear) == 0.0F);

    const runtime::AxisResponse power{.deadzone = 0.15F,
                                      .saturation = 0.95F,
                                      .curve = runtime::ResponseCurve::Power,
                                      .exponent = 2.0F};
    CHECK(runtime::applyResponse(0.55F, power) == doctest::Approx(0.25));
    CHECK(runtime::applyResponse(-0.55F, power) == doctest::Approx(-0.25));
    CHECK(runtime::applyResponse(0.95F, power) == 1.0F);

    // Radial: the magnitude is shaped, the direction kept (no axial snapping).
    const auto small = runtime::applyRadialResponse(0.1F, 0.1F, linear);
    CHECK(small[0] == 0.0F);
    CHECK(small[1] == 0.0F);
    const auto full = runtime::applyRadialResponse(0.6F, 0.8F, linear);
    CHECK(full[0] == doctest::Approx(0.6));
    CHECK(full[1] == doctest::Approx(0.8));
    const auto half = runtime::applyRadialResponse(0.0F, -0.55F, linear);
    CHECK(half[0] == 0.0F);
    CHECK(half[1] == doctest::Approx(-0.5));
    const auto diagonal = runtime::applyRadialResponse(0.3889F, 0.3889F, linear);
    CHECK(diagonal[0] == doctest::Approx(diagonal[1]));
    CHECK(std::hypot(diagonal[0], diagonal[1]) == doctest::Approx(0.5).epsilon(0.01));
}

TEST_CASE("gamepad and keyboard input map through deadzones to action slots") {
    ActionMapper mapper(testMap());
    const auto move = slot(mapper, "Move");
    const auto fire = slot(mapper, "Fire");
    const auto zoom = slot(mapper, "Zoom");
    CHECK(move.kind == ActionKind::Stick);
    CHECK(zoom.index == 2); // Move takes axis slots 0 and 1.

    mapper.push(connect(1, platform::GamepadFamily::Xbox, 10));
    mapper.push(stick(1, platform::GamepadAxis::LeftX, 0.1F, 20)); // Inside the deadzone.
    mapper.push(stick(1, platform::GamepadAxis::LeftTrigger, 0.5F, 30));
    mapper.push(stick(1, platform::GamepadAxis::RightTrigger, 0.7F, 40));
    runtime::ActionState state = mapper.sample(100);
    CHECK(state.axes.at(move.index) == 0.0F);
    CHECK(state.axes.at(zoom.index) == doctest::Approx(0.25)); // ((0.5-0.1)/0.8)^2
    // Fire: shaped trigger (0.7-0.15)/0.8 = 0.6875 >= 0.6.
    CHECK(runtime::held(state, fire));
    CHECK(runtime::pressed(state, fire));

    // The keyboard stick: diagonal normalized; the larger of stick and keys wins.
    mapper.push(key(platform::KeyCode::W, true, 110));
    mapper.push(key(platform::KeyCode::D, true, 111));
    mapper.push(stick(1, platform::GamepadAxis::RightTrigger, 0.0F, 112));
    state = mapper.sample(200);
    CHECK(state.axes.at(move.index) == doctest::Approx(std::sqrt(0.5)));
    CHECK(state.axes.at(move.index + 1U) == doctest::Approx(std::sqrt(0.5)));
    CHECK_FALSE(runtime::held(state, fire));
    CHECK((state.released >> fire.index & 1U) == 1U);

    // Pointer motion adds per tick (+y up) and resets.
    mapper.push(key(platform::KeyCode::W, false, 210));
    mapper.push(key(platform::KeyCode::D, false, 210));
    mapper.push({220, platform::MouseDeltaEvent{.dx = 4.0, .dy = 2.0}});
    state = mapper.sample(300);
    CHECK(state.axes.at(move.index) == doctest::Approx(2.0));
    CHECK(state.axes.at(move.index + 1U) == doctest::Approx(-1.0));
    CHECK(mapper.sample(400).axes.at(move.index) == 0.0F);

    // A disconnected pad's held input is gone.
    mapper.push(stick(1, platform::GamepadAxis::LeftTrigger, 1.0F, 410));
    CHECK(mapper.sample(500).axes.at(zoom.index) == doctest::Approx(1.0));
    mapper.push({510, platform::GamepadDisconnectedEvent{.id = 1}});
    CHECK(mapper.sample(600).axes.at(zoom.index) == 0.0F);
}

TEST_CASE("events count toward the tick their timestamp falls in") {
    ActionMapper mapper(testMap());
    const auto jump = slot(mapper, "Jump");
    // Pushed out of order and across ticks: the mapper merges by timestamp.
    mapper.push(key(platform::KeyCode::Space, false, 250));
    mapper.push(key(platform::KeyCode::Space, true, 150));
    mapper.push(key(platform::KeyCode::Space, true, 260));
    mapper.push(key(platform::KeyCode::Space, false, 270));

    const runtime::ActionState tick0 = mapper.sample(100);
    CHECK(tick0 == runtime::ActionState{});
    const runtime::ActionState tick1 = mapper.sample(200);
    CHECK(runtime::held(tick1, jump));
    CHECK(runtime::pressed(tick1, jump));
    // Release, press and release inside one tick: a tap (pressed and released, not held).
    const runtime::ActionState tick2 = mapper.sample(300);
    CHECK_FALSE(runtime::held(tick2, jump));
    CHECK(runtime::pressed(tick2, jump));
    CHECK((tick2.released >> jump.index & 1U) == 1U);
    CHECK(runtime::validateActionState(tick2).has_value());
    CHECK(mapper.sample(400) == runtime::ActionState{});

    // A late event (stamped before the last sampled tick end) counts toward the next tick.
    mapper.push(key(platform::KeyCode::Space, true, 350));
    CHECK(runtime::held(mapper.sample(500), jump));
    // Losing focus releases keys: the compositor sends no releases to an unfocused window.
    mapper.push({510, platform::FocusEvent{.focused = false}});
    const runtime::ActionState unfocused = mapper.sample(600);
    CHECK_FALSE(runtime::held(unfocused, jump));
    CHECK((unfocused.released >> jump.index & 1U) == 1U);
}

TEST_CASE("glyphs follow the last deliberately used device family") {
    ActionMapper mapper(testMap());
    const std::size_t jump = mapper.map().find("Jump").value_or(0);
    CHECK(mapper.glyphSet() == GlyphSet::KeyboardMouse);
    REQUIRE(mapper.promptBinding(jump) != nullptr);
    CHECK(std::holds_alternative<runtime::KeyBinding>(*mapper.promptBinding(jump)));

    // Connecting and stick drift do not switch; a button press does.
    mapper.push(connect(4, platform::GamepadFamily::PlayStation, 1));
    mapper.push(stick(4, platform::GamepadAxis::LeftX, 0.2F, 2));
    (void)mapper.sample(10);
    CHECK(mapper.glyphSet() == GlyphSet::KeyboardMouse);
    mapper.push(button(4, platform::GamepadButton::South, true, 11));
    (void)mapper.sample(20);
    CHECK(mapper.glyphSet() == GlyphSet::PlayStation);
    const auto* prompt = mapper.promptBinding(jump);
    REQUIRE(prompt != nullptr);
    const auto& padButton = std::get<runtime::GamepadButtonBinding>(*prompt);
    CHECK(runtime::gamepadButtonGlyph(padButton.button, mapper.glyphSet()) == "Cross");

    // Releases and tiny pointer jitter keep the gamepad glyphs; a key press switches back.
    mapper.push(button(4, platform::GamepadButton::South, false, 21));
    mapper.push(key(platform::KeyCode::Space, false, 22));
    mapper.push({23, platform::MouseDeltaEvent{.dx = 1.0, .dy = 0.5}});
    mapper.push({24, platform::MouseMoveEvent{.x = 100.0, .y = 100.0}}); // First position.
    (void)mapper.sample(30);
    CHECK(mapper.glyphSet() == GlyphSet::PlayStation);
    mapper.push(key(platform::KeyCode::E, true, 31));
    (void)mapper.sample(40);
    CHECK(mapper.glyphSet() == GlyphSet::KeyboardMouse);

    // A second pad of another family: a deliberate trigger pull switches to its glyphs.
    mapper.push(connect(5, platform::GamepadFamily::Xbox, 41));
    mapper.push(stick(5, platform::GamepadAxis::RightTrigger, 0.8F, 42));
    (void)mapper.sample(50);
    CHECK(mapper.glyphSet() == GlyphSet::Xbox);
    CHECK(runtime::gamepadButtonGlyph(platform::GamepadButton::South, GlyphSet::Xbox) == "A");
    CHECK(runtime::gamepadButtonGlyph(platform::GamepadButton::South, GlyphSet::Nintendo) == "B");

    // Absolute pointer travel and scrolling count as mouse use.
    mapper.push({51, platform::MouseMoveEvent{.x = 110.0, .y = 100.0}});
    (void)mapper.sample(60);
    CHECK(mapper.glyphSet() == GlyphSet::KeyboardMouse);
    mapper.push(connect(6, platform::GamepadFamily::Generic, 61));
    mapper.push(button(6, platform::GamepadButton::Start, true, 62));
    (void)mapper.sample(70);
    CHECK(mapper.glyphSet() == GlyphSet::GenericGamepad);
    mapper.push({71, platform::ScrollEvent{.dy = 1.0}});
    (void)mapper.sample(80);
    CHECK(mapper.glyphSet() == GlyphSet::KeyboardMouse);
}

TEST_CASE("action maps reject invalid definitions") {
    const auto fails = [](std::vector<ActionDesc> actions) {
        return !runtime::ActionMap::create(std::move(actions)).has_value();
    };
    CHECK(fails({ActionDesc{.name = "A"}, ActionDesc{.name = "A"}}));
    CHECK(fails({ActionDesc{.name = ""}}));
    CHECK(fails({ActionDesc{.name = "A", .bindings = {runtime::KeyAxisBinding{}}}}));
    CHECK(fails({ActionDesc{
        .name = "A", .kind = ActionKind::Axis, .bindings = {runtime::GamepadStickBinding{}}}}));
    CHECK(fails({ActionDesc{
        .name = "A", .kind = ActionKind::Stick, .bindings = {runtime::GamepadAxisBinding{}}}}));
    CHECK(fails({ActionDesc{.name = "A", .response = {.deadzone = 0.5F, .saturation = 0.4F}}}));
    CHECK(fails({ActionDesc{.name = "A", .pressThreshold = 0.0F}}));
    // Out-of-range enums (a data-driven map) and a mouse scale that would overflow.
    CHECK(fails({ActionDesc{.name = "A",
                            .bindings = {runtime::KeyBinding{.key = platform::KeyCode::Count}}}}));
    CHECK(fails({ActionDesc{
        .name = "A",
        .bindings = {runtime::GamepadButtonBinding{.button = platform::GamepadButton::Count}}}}));
    CHECK(fails({ActionDesc{
        .name = "A",
        .kind = ActionKind::Axis,
        .bindings = {runtime::GamepadAxisBinding{.axis = platform::GamepadAxis::Count}}}}));
    CHECK(fails({ActionDesc{.name = "A",
                            .kind = ActionKind::Stick,
                            .bindings = {runtime::MouseMotionBinding{.scale = 1e30F}}}}));
    std::vector<ActionDesc> sticks;
    sticks.reserve(9);
    for (int i = 0; i < 9; ++i) {
        sticks.push_back(ActionDesc{.name = std::to_string(i), .kind = ActionKind::Stick});
    }
    CHECK(fails(sticks)); // 18 axis slots.
    sticks.pop_back();
    CHECK_FALSE(fails(sticks));
}

TEST_CASE("the action state is world input: journaled, hashed, rolled back, replayed") {
    auto world = runtime::World::create(runtime::Registry{});
    REQUIRE(world.has_value());
    world->setJournaling(true);
    const auto session = world->snapshot();
    const std::uint64_t revision = world->revision();
    const std::uint64_t before = world->stateHash();

    runtime::ActionState input{.held = 0b10, .pressed = 0b10, .released = 0, .axes = {}};
    input.axes.at(0) = 0.5F;
    REQUIRE(world->apply(runtime::SetActionState{input}));
    CHECK(world->actions() == input);
    CHECK(world->revision() == revision); // Not a scene edit.
    CHECK(world->stateHash() != before);
    REQUIRE(world->journal().size() == 1);
    CHECK(std::holds_alternative<runtime::SetActionState>(world->journal()[0].command));

    runtime::ActionState bad = input;
    bad.axes.at(1) = std::numeric_limits<float>::infinity();
    CHECK_FALSE(world->apply(runtime::SetActionState{bad}));
    bad = runtime::ActionState{.held = 0, .pressed = 1, .released = 0, .axes = {}};
    CHECK_FALSE(world->apply(runtime::SetActionState{bad}));

    // Rollback restores the action state of the transaction start.
    REQUIRE(world->begin());
    REQUIRE(world->apply(runtime::SetActionState{runtime::ActionState{}}));
    REQUIRE(world->rollback());
    CHECK(world->actions() == input);

    // Snapshots carry it; sessions round-trip it.
    world->tick();
    const runtime::Snapshot snapshot = world->snapshot();
    CHECK(snapshot.actions == input);
    auto resumed = runtime::World::create(snapshot);
    REQUIRE(resumed.has_value());
    CHECK(resumed->stateHash() == world->stateHash());

    const runtime::Session written{.start = snapshot, .journal = {}, .hashes = {1, 2}};
    const auto read = runtime::readSession(runtime::writeSession(written));
    REQUIRE(read.has_value());
    CHECK(read->start.actions == input);

    const auto replayed = runtime::World::replay(session, world->journal(), 1);
    REQUIRE(replayed.has_value());
    CHECK(replayed->front() == world->stateHash());
}
