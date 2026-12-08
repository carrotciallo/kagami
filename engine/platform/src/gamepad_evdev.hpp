// SPDX-License-Identifier: Apache-2.0
#pragma once

// evdev gamepad decoding without OS calls (docs/input.md): the Linux backend reads device
// capabilities and input_event records and hands them to EvdevGamepad as plain values, which
// is also how tests replay recorded devices. Codes are those of linux/input-event-codes.h.

#include "gamepad_mapping.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace kagami::platform::detail {

namespace evdev {
inline constexpr std::uint16_t kEvSyn = 0x00;
inline constexpr std::uint16_t kEvKey = 0x01;
inline constexpr std::uint16_t kEvAbs = 0x03;
inline constexpr std::uint16_t kSynReport = 0;
inline constexpr std::uint16_t kSynDropped = 3;
inline constexpr std::uint16_t kBtnMisc = 0x100;
inline constexpr std::uint16_t kBtnJoystick = 0x120;
inline constexpr std::uint16_t kBtnSouth = 0x130;
inline constexpr std::uint16_t kKeyMax = 0x2FF;
inline constexpr std::uint16_t kAbsHat0X = 0x10;
inline constexpr std::uint16_t kAbsHat3Y = 0x17;
inline constexpr std::uint16_t kAbsMax = 0x3F;
} // namespace evdev

struct EvdevAbs {
    std::uint16_t code = 0;
    std::int32_t value = 0;
    std::int32_t minimum = 0;
    std::int32_t maximum = 0;
};

/// What EVIOCGID / EVIOCGNAME / EVIOCGBIT / EVIOCGKEY / EVIOCGABS report.
struct EvdevDeviceDesc {
    std::string name;
    std::uint16_t bus = 0;
    std::uint16_t vendor = 0;
    std::uint16_t product = 0;
    std::uint16_t version = 0;
    std::vector<std::uint16_t> keys;    ///< EV_KEY codes the device has.
    std::vector<std::uint16_t> pressed; ///< EV_KEY codes currently down.
    std::vector<EvdevAbs> axes;         ///< EV_ABS codes the device has, with current values.
};

struct EvdevInput {
    std::uint16_t type = 0;
    std::uint16_t code = 0;
    std::int32_t value = 0;
};

class EvdevGamepad {
public:
    /// nullopt when the device has no SDL_GameControllerDB entry in `db` and does not follow
    /// the kernel gamepad layout (BTN_SOUTH), i.e. it is not a gamepad.
    [[nodiscard]] static std::optional<EvdevGamepad> create(const EvdevDeviceDesc& desc,
                                                            const MappingDb& db);

    [[nodiscard]] const GamepadInfo& info() const noexcept { return info_; }
    /// True when the mapping came from the database rather than the kernel layout.
    [[nodiscard]] bool fromDatabase() const noexcept { return fromDatabase_; }
    [[nodiscard]] GamepadState state() const { return mapJoystick(mapping_, raw_); }

    enum class Step : std::uint8_t {
        Pending, ///< Inside a frame: wait for SYN_REPORT.
        Frame,   ///< A frame ended: state() is current.
        Resync,  ///< The kernel dropped events: call resync() with the device's current state.
    };
    [[nodiscard]] Step feed(const EvdevInput& input);
    void resync(std::span<const std::uint16_t> pressed, std::span<const EvdevAbs> axes);

private:
    void numberInputs(const EvdevDeviceDesc& desc);
    [[nodiscard]] GamepadMapping kernelMapping() const;
    void setKey(std::uint16_t code, bool down);
    void setAbs(std::uint16_t code, std::int32_t value);

    GamepadMapping mapping_;
    GamepadInfo info_;
    JoystickState raw_;
    std::vector<std::int16_t> buttonIndex_; ///< By key code; -1 when absent.
    std::array<std::int8_t, evdev::kAbsMax + 1> axisIndex_{};
    std::array<std::int8_t, 4> hatIndex_{}; ///< Per ABS_HATn pair; -1 when absent.
    std::array<std::int8_t, 8> hatValue_{}; ///< Sign of ABS_HAT0X..ABS_HAT3Y.
    std::array<std::array<std::int32_t, 2>, evdev::kAbsMax + 1> absRange_{};
    bool dropped_ = false;
    bool fromDatabase_ = false;
};

} // namespace kagami::platform::detail
