// SPDX-License-Identifier: Apache-2.0
#pragma once

// Gamepads (Charter §18): hot-plugged controllers reported as timestamped, layout-normalized
// events. Every controller is presented with one standard layout (SDL_GameControllerDB names);
// action mapping, deadzones and response curves happen in `runtime`.
//
// Axis conventions: sticks in [-1, 1] with +X right and +Y up (pushed away from the player);
// triggers in [0, 1]. Values are raw: no deadzone is applied here.
//
// Backends: Linux uses libudev hot-plugging, evdev (mapped through SDL_GameControllerDB or the
// kernel gamepad layout) and hidraw for DualSense; Windows uses XInput (docs/input.md).

#include <kagami/core/error.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <variant>
#include <vector>

namespace kagami::platform {

/// Standard layout buttons; South/East/West/North are the face buttons by position.
enum class GamepadButton : std::uint8_t {
    South,
    East,
    West,
    North,
    Back,
    Guide,
    Start,
    LeftStick,
    RightStick,
    LeftShoulder,
    RightShoulder,
    DpadUp,
    DpadDown,
    DpadLeft,
    DpadRight,
    Misc1,
    RightPaddle1,
    LeftPaddle1,
    RightPaddle2,
    LeftPaddle2,
    Touchpad,
    Count,
};

enum class GamepadAxis : std::uint8_t {
    LeftX,
    LeftY,
    RightX,
    RightY,
    LeftTrigger,
    RightTrigger,
    Count,
};

/// Controller family, for button glyphs.
enum class GamepadFamily : std::uint8_t { Generic, Xbox, PlayStation, Nintendo };

/// Family from a USB vendor id (Microsoft, Sony, Nintendo; anything else is Generic).
[[nodiscard]] GamepadFamily gamepadFamilyFromVendor(std::uint16_t vendor) noexcept;

struct GamepadInfo {
    std::array<char, 64> name{}; ///< UTF-8, NUL-terminated.
    std::uint16_t vendor = 0;
    std::uint16_t product = 0;
    GamepadFamily family = GamepadFamily::Generic;
};

/// `id` is unique per connection within a process: a replugged controller gets a new id.
struct GamepadConnectedEvent {
    std::uint32_t id = 0;
    GamepadInfo info;
};

/// Sent after the device is gone; buttons it held count as released.
struct GamepadDisconnectedEvent {
    std::uint32_t id = 0;
};

struct GamepadButtonEvent {
    std::uint32_t id = 0;
    GamepadButton button = GamepadButton::South;
    bool pressed = false;
};

struct GamepadAxisEvent {
    std::uint32_t id = 0;
    GamepadAxis axis = GamepadAxis::LeftX;
    float value = 0.0F;
};

using GamepadEventPayload = std::variant<GamepadConnectedEvent, GamepadDisconnectedEvent,
                                         GamepadButtonEvent, GamepadAxisEvent>;

/// Nanoseconds on platform::monotonicNanoseconds()'s clock.
struct GamepadEvent {
    std::uint64_t timestampNs = 0;
    GamepadEventPayload payload;
};

/// The OS gamepad backend of this host.
class Gamepads {
public:
    /// Fails only when the OS service itself is unusable (no udev, no XInput DLL). Controllers
    /// the process may not open (permissions) are skipped with a log message.
    [[nodiscard]] static Result<std::unique_ptr<Gamepads>> create();

    Gamepads() = default;
    Gamepads(const Gamepads&) = delete;
    Gamepads& operator=(const Gamepads&) = delete;
    Gamepads(Gamepads&&) = delete;
    Gamepads& operator=(Gamepads&&) = delete;
    virtual ~Gamepads() = default;

    /// Non-blocking: handles hot-plug notifications, reads pending device input and appends
    /// the resulting events to `out` in order. Controllers already present at create() are
    /// reported as connected by the first poll.
    virtual void poll(std::vector<GamepadEvent>& out) = 0;
};

} // namespace kagami::platform
