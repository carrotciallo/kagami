// SPDX-License-Identifier: Apache-2.0
// Gamepad backend tests without hardware: SDL_GameControllerDB parsing and lookup, mapping
// evaluation, recorded evdev devices driven through hot-plug, and DualSense HID reports.
#include "gamepad_evdev.hpp"
#include "gamepad_mapping.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <ostream> // MSVC: doctest prints string_view through operator<<.
#include <span>
#include <string_view>
#include <variant>
#include <vector>

namespace detail = kagami::platform::detail;
using kagami::platform::GamepadAxis;
using kagami::platform::GamepadAxisEvent;
using kagami::platform::GamepadButton;
using kagami::platform::GamepadButtonEvent;
using kagami::platform::GamepadConnectedEvent;
using kagami::platform::GamepadDisconnectedEvent;
using kagami::platform::GamepadEvent;
using kagami::platform::GamepadFamily;

namespace {

/// REQUIRE for optionals in a form clang-tidy's optional-access analysis can follow.
template <typename T>
T& unwrap(std::optional<T>& value) {
    REQUIRE(value.has_value());
    if (!value) {
        std::abort();
    }
    return *value;
}

constexpr std::string_view kXboxLine =
    "030000005e040000120b00000b050000,Microsoft Xbox Series Controller,a:b0,b:b1,back:b6,"
    "dpdown:h0.4,dpleft:h0.8,dpright:h0.2,dpup:h0.1,guide:b8,leftshoulder:b4,leftstick:b9,"
    "lefttrigger:a2,leftx:a0,lefty:a1,rightshoulder:b5,rightstick:b10,righttrigger:a5,rightx:a3,"
    "righty:a4,start:b7,x:b2,y:b3,platform:Linux,";

std::size_t button(GamepadButton b) {
    return static_cast<std::size_t>(b);
}
float axis(const detail::GamepadState& state, GamepadAxis a) {
    return state.axes.at(static_cast<std::size_t>(a));
}

/// An Xbox-like evdev device as EVIOCG* reports it (kernel gamepad layout).
detail::EvdevDeviceDesc xboxDevice(std::uint16_t version = 0x050B) {
    return detail::EvdevDeviceDesc{
        .name = "Microsoft Xbox Series Controller",
        .bus = 0x03,
        .vendor = 0x045E,
        .product = 0x0B12,
        .version = version,
        .keys = {0x130, 0x131, 0x133, 0x134, 0x136, 0x137, 0x13A, 0x13B, 0x13C, 0x13D, 0x13E},
        .pressed = {},
        .axes = {{0x00, 0, -32768, 32767},
                 {0x01, 0, -32768, 32767},
                 {0x02, 0, 0, 1023},
                 {0x03, 0, -32768, 32767},
                 {0x04, 0, -32768, 32767},
                 {0x05, 0, 0, 1023},
                 {0x10, 0, -1, 1},
                 {0x11, 0, -1, 1}}};
}

/// Feeds a frame and returns the hub events it produced.
std::vector<GamepadEvent> frame(detail::EvdevGamepad& pad, detail::GamepadHub& hub,
                                std::uint64_t key, std::vector<detail::EvdevInput> inputs,
                                std::uint64_t timestampNs) {
    inputs.push_back({detail::evdev::kEvSyn, detail::evdev::kSynReport, 0});
    std::vector<GamepadEvent> out;
    for (const detail::EvdevInput& input : inputs) {
        if (pad.feed(input) == detail::EvdevGamepad::Step::Frame) {
            hub.update(key, pad.state(), timestampNs, out);
        }
    }
    return out;
}

} // namespace

TEST_CASE("SDL_GameControllerDB lines parse into mapping elements") {
    auto parsed = detail::parseMappingLine(kXboxLine, "Linux");
    REQUIRE(parsed.has_value());
    const detail::GamepadMapping& mapping = unwrap(*parsed);
    CHECK(mapping.name == "Microsoft Xbox Series Controller");
    CHECK(mapping.elements.size() == 21);
    CHECK(mapping.guid[4] == 0x5E);
    CHECK(mapping.guid[5] == 0x04);

    // Other platforms, comments and blank lines are skipped; damage is an error.
    CHECK_FALSE(detail::parseMappingLine(kXboxLine, "Windows")->has_value());
    CHECK_FALSE(detail::parseMappingLine("# comment", "Linux")->has_value());
    CHECK_FALSE(detail::parseMappingLine("", "Linux")->has_value());
    CHECK_FALSE(detail::parseMappingLine("zz,Bad,a:b0,platform:Linux,", "Linux").has_value());
    // Lines of other platforms and SDL's pseudo-GUID lines are skipped before validation, as
    // the full database holds both.
    CHECK_FALSE(detail::parseMappingLine("zz,Other,a:b0,platform:Windows,", "Linux")->has_value());
    CHECK_FALSE(detail::parseMappingLine("xinput,XInput Controller,a:b0,platform:Linux,", "Linux")
                    ->has_value());
    CHECK_FALSE(detail::parseMappingLine(
                    "030000005e040000120b00000b050000,Bad,a:q0,platform:Linux,", "Linux")
                    .has_value());
    // Unknown fields (hints, SDK filters, unexposed outputs) are ignored.
    auto hinted = detail::parseMappingLine(
        "030000005e040000120b00000b050000,X,a:b0,misc2:b9,hint:!SDL_X:=1,platform:Linux,", "Linux");
    REQUIRE(hinted.has_value());
    CHECK(unwrap(*hinted).elements.size() == 1);
}

TEST_CASE("half-axis, inverted and hat inputs map like SDL") {
    auto parsed = detail::parseMappingLine(
        "03000000000000000000000000000000,Odd,+leftx:+a0,-leftx:-a0,lefttrigger:a1~,"
        "righttrigger:b0,dpup:h0.1,dpleft:h0.8,a:+a2,platform:Linux,",
        "Linux");
    REQUIRE(parsed.has_value());
    const detail::GamepadMapping& odd = unwrap(*parsed);
    detail::JoystickState raw{.buttons = {1}, .axes = {-0.5F, 1.0F, 0.75F}, .hats = {9}};
    const detail::GamepadState state = detail::mapJoystick(odd, raw);
    CHECK(axis(state, GamepadAxis::LeftX) == doctest::Approx(-0.5));
    CHECK(axis(state, GamepadAxis::LeftTrigger) == doctest::Approx(0.0));  // Inverted: rest.
    CHECK(axis(state, GamepadAxis::RightTrigger) == doctest::Approx(1.0)); // Digital trigger.
    CHECK(state.buttons.test(button(GamepadButton::DpadUp)));
    CHECK(state.buttons.test(button(GamepadButton::DpadLeft)));
    CHECK(state.buttons.test(button(GamepadButton::South))); // +a2 at 0.75 >= half.

    raw.axes = {0.25F, -1.0F, -0.2F};
    raw.buttons = {0};
    const detail::GamepadState next = detail::mapJoystick(odd, raw);
    CHECK(axis(next, GamepadAxis::LeftX) == doctest::Approx(0.25));
    CHECK(axis(next, GamepadAxis::LeftTrigger) == doctest::Approx(1.0));
    CHECK(axis(next, GamepadAxis::RightTrigger) == doctest::Approx(0.0));
    CHECK_FALSE(next.buttons.test(button(GamepadButton::South)));
}

TEST_CASE("split axis halves combine and whole axes press past half travel") {
    auto parsed = detail::parseMappingLine(
        "03000000000000000000000000000000,Split,-leftx:+a0,+leftx:+a1,b:a2,platform:Linux,",
        "Linux");
    REQUIRE(parsed.has_value());
    const detail::GamepadMapping& split = unwrap(*parsed);
    detail::JoystickState raw{.buttons = {}, .axes = {0.8F, 0.0F, 0.0F}, .hats = {}};
    detail::GamepadState state = detail::mapJoystick(split, raw);
    CHECK(axis(state, GamepadAxis::LeftX) == doctest::Approx(-0.8)); // The resting half keeps it.
    CHECK_FALSE(state.buttons.test(button(GamepadButton::East)));    // A centered axis is up.
    raw.axes = {0.0F, 0.6F, 0.6F};
    state = detail::mapJoystick(split, raw);
    CHECK(axis(state, GamepadAxis::LeftX) == doctest::Approx(0.6));
    CHECK(state.buttons.test(button(GamepadButton::East)));
}

TEST_CASE("database lookup falls back from CRC to version, last entry wins") {
    const auto db = detail::MappingDb::parse(
        "03000000aaaa0000bbbb000001000000,Old,a:b0,platform:Linux,\n"
        "03000000aaaa0000bbbb000001000000,New,a:b1,platform:Linux,\n"
        "03000000cccc0000dddd000000000000,Versionless,a:b0,platform:Linux,\n",
        "Linux");
    REQUIRE(db.has_value());
    CHECK(db->size() == 2);
    // Device GUIDs carry the name CRC; the database's do not.
    const auto withCrc = detail::linuxJoystickGuid(0x03, 0xAAAA, 0xBBBB, 0x0001, "pad");
    CHECK(withCrc[2] != 0);
    const auto* found = db->find(withCrc);
    REQUIRE(found != nullptr);
    CHECK(found->name == "New");
    const auto* versionless =
        db->find(detail::linuxJoystickGuid(0x03, 0xCCCC, 0xDDDD, 0x0302, "x"));
    REQUIRE(versionless != nullptr);
    CHECK(versionless->name == "Versionless");
    CHECK(db->find(detail::linuxJoystickGuid(0x03, 0x1111, 0x2222, 0, "")) == nullptr);
}

TEST_CASE("the embedded database parses") {
#ifdef _WIN32
    CHECK(detail::MappingDb::builtin().size() == 0); // XInput needs no mapping table.
#else
    // Every Linux entry of the pinned database parses (a damaged line would assert).
    CHECK(detail::MappingDb::builtin().size() > 500);
    auto guid = detail::parseJoystickGuid("030000005e040000120b00000b050000");
    CHECK(detail::MappingDb::builtin().find(unwrap(guid)) != nullptr);
#endif
}

TEST_CASE("hot-plug: a recorded evdev gamepad connects, reports and disconnects") {
    detail::GamepadHub hub;
    std::vector<GamepadEvent> out;
    const auto db = detail::MappingDb::parse(kXboxLine, "Linux");
    REQUIRE(db.has_value());

    // Plugged in with the stick held left and A down: the connection carries that state.
    detail::EvdevDeviceDesc desc = xboxDevice();
    desc.pressed = {0x130};
    desc.axes[0].value = -32768;
    auto created = detail::EvdevGamepad::create(desc, *db);
    detail::EvdevGamepad& pad = unwrap(created);
    CHECK(pad.fromDatabase());
    CHECK(pad.info().family == GamepadFamily::Xbox);
    hub.connect(7, pad.info(), pad.state(), 100, out);
    REQUIRE(out.size() == 3);
    const auto& connected = std::get<GamepadConnectedEvent>(out[0].payload);
    CHECK(connected.id == 1);
    CHECK(std::get<GamepadButtonEvent>(out[1].payload).button == GamepadButton::South);
    CHECK(std::get<GamepadAxisEvent>(out[2].payload).value == doctest::Approx(-1.0));
    CHECK(hub.connected(7));

    // A frame: release A, stick up (evdev Y min = up), trigger full, d-pad right via hat.
    auto events = frame(pad, hub, 7,
                        {{detail::evdev::kEvKey, 0x130, 0},
                         {detail::evdev::kEvAbs, 0x00, 0},
                         {detail::evdev::kEvAbs, 0x01, -32768},
                         {detail::evdev::kEvAbs, 0x05, 1023},
                         {detail::evdev::kEvAbs, 0x10, 1}},
                        200);
    REQUIRE(events.size() == 5);
    CHECK(events[0].timestampNs == 200);
    CHECK(std::get<GamepadButtonEvent>(events[0].payload).button == GamepadButton::South);
    CHECK_FALSE(std::get<GamepadButtonEvent>(events[0].payload).pressed);
    CHECK(std::get<GamepadButtonEvent>(events[1].payload).button == GamepadButton::DpadRight);
    CHECK(std::get<GamepadAxisEvent>(events[2].payload).axis == GamepadAxis::LeftX);
    CHECK(std::get<GamepadAxisEvent>(events[3].payload).axis == GamepadAxis::LeftY);
    CHECK(std::get<GamepadAxisEvent>(events[3].payload).value == doctest::Approx(1.0));
    CHECK(std::get<GamepadAxisEvent>(events[4].payload).axis == GamepadAxis::RightTrigger);
    CHECK(std::get<GamepadAxisEvent>(events[4].payload).value == doctest::Approx(1.0));

    // Values inside an unfinished frame are not reported; a frame without change is silent.
    CHECK(pad.feed({detail::evdev::kEvKey, 0x131, 1}) == detail::EvdevGamepad::Step::Pending);
    CHECK(frame(pad, hub, 7, {}, 300).size() == 1);
    CHECK(frame(pad, hub, 7, {}, 400).empty());

    // Unplugged: one disconnection; a replug of the same node is a new connection id.
    out.clear();
    hub.disconnect(7, 500, out);
    hub.disconnect(7, 501, out); // A second remove notification is ignored.
    REQUIRE(out.size() == 1);
    CHECK(std::get<GamepadDisconnectedEvent>(out[0].payload).id == 1);
    CHECK_FALSE(hub.connected(7));
    out.clear();
    auto replugged = detail::EvdevGamepad::create(xboxDevice(), *db);
    hub.connect(7, unwrap(replugged).info(), unwrap(replugged).state(), 600, out);
    REQUIRE(out.size() == 1);
    CHECK(std::get<GamepadConnectedEvent>(out[0].payload).id == 2);
}

TEST_CASE("devices with more than 256 buttons keep distinct button indices") {
    const auto db = detail::MappingDb::parse("", "Linux");
    REQUIRE(db.has_value());
    detail::EvdevDeviceDesc desc = xboxDevice();
    desc.product = 0x7777; // Not in the database: the kernel mapping applies.
    desc.keys.clear();
    for (std::uint16_t code = 0x120; code <= 0x2FF; ++code) {
        desc.keys.push_back(code);
    }
    desc.pressed = {0x120}; // BTN_TRIGGER is button 0; BTN_DPAD_UP is button 256.
    auto created = detail::EvdevGamepad::create(desc, *db);
    const detail::EvdevGamepad& pad = unwrap(created);
    CHECK_FALSE(pad.fromDatabase());
    CHECK_FALSE(pad.state().buttons.test(button(GamepadButton::DpadUp)));
}

TEST_CASE("hot-plug: dropped events resynchronize from the device state") {
    detail::GamepadHub hub;
    std::vector<GamepadEvent> out;
    auto created = detail::EvdevGamepad::create(xboxDevice(), detail::MappingDb{});
    detail::EvdevGamepad& pad = unwrap(created);
    CHECK_FALSE(pad.fromDatabase()); // Kernel gamepad layout.
    hub.connect(3, pad.info(), pad.state(), 0, out);

    CHECK(pad.feed({detail::evdev::kEvSyn, detail::evdev::kSynDropped, 0}) ==
          detail::EvdevGamepad::Step::Pending);
    CHECK(pad.feed({detail::evdev::kEvKey, 0x131, 1}) == detail::EvdevGamepad::Step::Pending);
    CHECK(pad.feed({detail::evdev::kEvSyn, detail::evdev::kSynReport, 0}) ==
          detail::EvdevGamepad::Step::Resync);
    CHECK_FALSE(pad.state().buttons.test(button(GamepadButton::East))); // Stale input dropped.

    const std::array<std::uint16_t, 1> pressed{0x133};
    const std::array<detail::EvdevAbs, 1> axes{{{0x02, 1023, 0, 1023}}};
    pad.resync(pressed, axes);
    out.clear();
    hub.update(3, pad.state(), 10, out);
    REQUIRE(out.size() == 2);
    CHECK(std::get<GamepadButtonEvent>(out[0].payload).button == GamepadButton::North);
    CHECK(std::get<GamepadAxisEvent>(out[1].payload).axis == GamepadAxis::LeftTrigger);
}

TEST_CASE("hot-plug: devices that are not gamepads are rejected") {
    const detail::EvdevDeviceDesc keyboardLike{
        .name = "Keyboard", .bus = 0x03, .vendor = 1, .product = 2, .keys = {30, 31, 32}};
    CHECK_FALSE(detail::EvdevGamepad::create(keyboardLike, detail::MappingDb{}).has_value());

    // A joystick without BTN_SOUTH is accepted only through a database entry.
    const detail::EvdevDeviceDesc stick{.name = "Stick",
                                        .bus = 0x03,
                                        .vendor = 0x1234,
                                        .product = 0x5678,
                                        .version = 0x0100,
                                        .keys = {0x120, 0x121},
                                        .axes = {{0x00, 0, 0, 255}}};
    CHECK_FALSE(detail::EvdevGamepad::create(stick, detail::MappingDb{}).has_value());
    const auto db = detail::MappingDb::parse(
        "03000000341200007856000000010000,Stick,a:b1,b:b0,leftx:a0,platform:Linux,", "Linux");
    REQUIRE(db.has_value());
    auto created = detail::EvdevGamepad::create(stick, *db);
    detail::EvdevGamepad& pad = unwrap(created);
    CHECK(pad.info().family == GamepadFamily::Generic);
    CHECK(pad.feed({detail::evdev::kEvKey, 0x121, 1}) == detail::EvdevGamepad::Step::Pending);
    CHECK(pad.feed({detail::evdev::kEvSyn, 0, 0}) == detail::EvdevGamepad::Step::Frame);
    CHECK(pad.state().buttons.test(button(GamepadButton::South)));
}

TEST_CASE("DualSense HID reports decode over USB and Bluetooth") {
    CHECK(detail::isDualSense(0x054C, 0x0CE6));
    CHECK(detail::isDualSense(0x054C, 0x0DF2));
    CHECK_FALSE(detail::isDualSense(0x054C, 0x09CC)); // DualShock 4

    std::array<std::uint8_t, 64> usb{};
    usb[0] = 0x01;
    usb[1] = 255; // LX right
    usb[2] = 0;   // LY up
    usb[3] = 128; // RX center
    usb[4] = 128;
    usb[5] = 255;   // L2
    usb[8] = 0x22;  // Cross (0x20), d-pad east (2)
    usb[9] = 0x21;  // L1 (0x01), Options (0x20)
    usb[10] = 0x01; // PS
    auto decoded = detail::decodeDualSenseReport(usb);
    const detail::GamepadState& state = unwrap(decoded);
    CHECK(axis(state, GamepadAxis::LeftX) == doctest::Approx(1.0));
    CHECK(axis(state, GamepadAxis::LeftY) == doctest::Approx(1.0));
    CHECK(axis(state, GamepadAxis::RightX) == doctest::Approx(0.0));
    CHECK(axis(state, GamepadAxis::LeftTrigger) == doctest::Approx(1.0));
    CHECK(state.buttons.test(button(GamepadButton::South)));
    CHECK(state.buttons.test(button(GamepadButton::DpadRight)));
    CHECK_FALSE(state.buttons.test(button(GamepadButton::DpadUp)));
    CHECK(state.buttons.test(button(GamepadButton::LeftShoulder)));
    CHECK(state.buttons.test(button(GamepadButton::Start)));
    CHECK(state.buttons.test(button(GamepadButton::Guide)));

    // Bluetooth full report 0x31 carries the same data one byte later.
    std::array<std::uint8_t, 78> bluetooth{};
    bluetooth[0] = 0x31;
    std::ranges::copy(std::span(usb).subspan(1, 11), std::span(bluetooth).subspan(2).begin());
    CHECK(detail::decodeDualSenseReport(bluetooth) == decoded);

    // The reduced Bluetooth report (before calibration was read) and other reports are ignored.
    std::array<std::uint8_t, 10> reduced{0x01};
    CHECK_FALSE(detail::decodeDualSenseReport(reduced).has_value());
    usb[0] = 0x05;
    CHECK_FALSE(detail::decodeDualSenseReport(usb).has_value());
    // Released hat (8) presses no d-pad button.
    usb[0] = 0x01;
    usb[8] = 0x08;
    usb[9] = 0;
    usb[10] = 0;
    auto released = detail::decodeDualSenseReport(usb);
    CHECK(unwrap(released).buttons.none());
}

TEST_CASE("the host backend opens and polls without controllers") {
    // Linux: libudev enumeration (CI has no controllers); Windows/Wine: the XInput DLL loads.
    auto pads = kagami::platform::Gamepads::create();
    REQUIRE(pads.has_value());
    std::vector<GamepadEvent> events;
    (*pads)->poll(events);
    (*pads)->poll(events);
    for (const GamepadEvent& event : events) {
        // Events of attached controllers are stamped on the monotonic clock.
        CHECK(event.timestampNs > 0);
    }
}
