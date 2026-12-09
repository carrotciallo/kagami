// SPDX-License-Identifier: Apache-2.0
#pragma once

// OS-independent gamepad plumbing shared by the backends (docs/input.md): the SDL_GameControllerDB
// mapping table, mapped device state, and the hub that turns per-device state into events.
// Nothing here touches the OS, so tests drive it with recorded device data on every host.

#include <kagami/core/error.hpp>
#include <kagami/platform/gamepad.hpp>

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace kagami::platform::detail {

inline constexpr std::size_t kGamepadButtonCount = static_cast<std::size_t>(GamepadButton::Count);
inline constexpr std::size_t kGamepadAxisCount = static_cast<std::size_t>(GamepadAxis::Count);

/// Mapped controller state in the conventions of gamepad.hpp.
struct GamepadState {
    std::bitset<kGamepadButtonCount> buttons;
    std::array<float, kGamepadAxisCount> axes{};

    friend bool operator==(const GamepadState&, const GamepadState&) = default;
};

// --- SDL_GameControllerDB ----------------------------------------------------------------------

/// SDL joystick GUID: bus, name CRC-16, vendor, product and version, little-endian 16-bit words.
using JoystickGuid = std::array<std::uint8_t, 16>;

[[nodiscard]] std::optional<JoystickGuid> parseJoystickGuid(std::string_view hex) noexcept;
/// The GUID SDL computes for a Linux evdev joystick with a USB-style vendor/product id.
[[nodiscard]] JoystickGuid linuxJoystickGuid(std::uint16_t bus, std::uint16_t vendor,
                                             std::uint16_t product, std::uint16_t version,
                                             std::string_view name) noexcept;

/// Part of an axis an input or output covers: Full, or the half on one side of center.
enum class AxisRange : std::uint8_t { Full, Positive, Negative };

/// Raw joystick inputs, numbered as SDL numbers them for the device.
struct ButtonInput {
    std::uint16_t index = 0; ///< evdev numbers up to 512 key codes.
};
struct AxisInput {
    std::uint8_t index = 0;
    AxisRange range = AxisRange::Full;
    bool invert = false;
};
struct HatInput {
    std::uint8_t index = 0;
    std::uint8_t mask = 0; ///< 1 up, 2 right, 4 down, 8 left.
};
using MappingInput = std::variant<ButtonInput, AxisInput, HatInput>;

struct AxisOutput {
    GamepadAxis axis = GamepadAxis::LeftX;
    AxisRange range = AxisRange::Full;
};
using MappingOutput = std::variant<GamepadButton, AxisOutput>;

struct MappingElement {
    MappingInput input;
    MappingOutput output;
};

struct GamepadMapping {
    JoystickGuid guid{};
    std::string name;
    std::vector<MappingElement> elements;
};

/// Parses one mapping line. Returns nullopt for comments, blank lines and lines of another
/// platform; fails on malformed lines. Unknown fields (hints, CRC, SDK filters) are ignored.
[[nodiscard]] Result<std::optional<GamepadMapping>> parseMappingLine(std::string_view line,
                                                                     std::string_view platform);

/// SDL_GameControllerDB lines embedded at build time: the Linux entries of the pinned database
/// (generated source on Linux; empty on Windows, whose XInput backend needs no mapping).
[[nodiscard]] std::span<const std::string_view> builtinGamepadDbLines() noexcept;

class MappingDb {
public:
    /// Parses a whole database for `platform` ("Linux", "Windows"); later lines override
    /// earlier lines with the same GUID, as in SDL.
    [[nodiscard]] static Result<MappingDb> parse(std::string_view text, std::string_view platform);
    /// builtinGamepadDbLines(), parsed once.
    [[nodiscard]] static const MappingDb& builtin();

    /// Exact GUID, then without the name CRC, then also without the version (SDL's order).
    [[nodiscard]] const GamepadMapping* find(const JoystickGuid& guid) const noexcept;
    [[nodiscard]] std::size_t size() const noexcept { return mappings_.size(); }

private:
    /// Sorts by GUID; among equal GUIDs the last one wins.
    [[nodiscard]] static MappingDb build(std::vector<GamepadMapping> mappings);

    std::vector<GamepadMapping> mappings_; ///< Sorted by GUID, unique.
};

/// Raw joystick state in SDL numbering. Sticks and triggers are normalized to [-1, 1].
struct JoystickState {
    std::vector<std::uint8_t> buttons;
    std::vector<float> axes;
    std::vector<std::uint8_t> hats; ///< HatInput masks.
};

/// Evaluates a mapping. Stick Y axes are flipped from SDL's +down to gamepad.hpp's +up.
[[nodiscard]] GamepadState mapJoystick(const GamepadMapping& mapping, const JoystickState& state);

// --- Hub -----------------------------------------------------------------------------------------

/// Tracks connected devices under backend keys (Linux: device number; XInput: slot), assigns
/// connection ids and emits the events that turn the previous state into the new one.
class GamepadHub {
public:
    /// Emits the connection, then the initial state's non-rest buttons and axes.
    void connect(std::uint64_t key, const GamepadInfo& info, const GamepadState& initial,
                 std::uint64_t timestampNs, std::vector<GamepadEvent>& out);
    void update(std::uint64_t key, const GamepadState& state, std::uint64_t timestampNs,
                std::vector<GamepadEvent>& out);
    void disconnect(std::uint64_t key, std::uint64_t timestampNs, std::vector<GamepadEvent>& out);
    [[nodiscard]] bool connected(std::uint64_t key) const noexcept;

private:
    struct Pad {
        std::uint64_t key = 0;
        std::uint32_t id = 0;
        GamepadState state;
    };
    std::vector<Pad> pads_;
    std::uint32_t nextId_ = 1;
};

// --- DualSense over hidraw -----------------------------------------------------------------------

[[nodiscard]] bool isDualSense(std::uint16_t vendor, std::uint16_t product) noexcept;
/// Decodes a full input report: USB report 0x01 (64 bytes) or Bluetooth report 0x31 (78 bytes).
/// Returns nullopt for any other report (e.g. the reduced Bluetooth report before the
/// calibration feature report switched the controller to full reports).
[[nodiscard]] std::optional<GamepadState>
decodeDualSenseReport(std::span<const std::uint8_t> report) noexcept;

} // namespace kagami::platform::detail
