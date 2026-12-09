// SPDX-License-Identifier: Apache-2.0
#include "gamepad_evdev.hpp"

#include <algorithm>
#include <cstddef>

namespace kagami::platform::detail {
namespace {

struct KernelButton {
    std::uint16_t code;
    GamepadButton button;
};
// The kernel gamepad layout (Documentation/input/gamepad.rst).
constexpr std::array kKernelButtons{
    KernelButton{0x130, GamepadButton::South},         // BTN_SOUTH
    KernelButton{0x131, GamepadButton::East},          // BTN_EAST
    KernelButton{0x133, GamepadButton::North},         // BTN_NORTH
    KernelButton{0x134, GamepadButton::West},          // BTN_WEST
    KernelButton{0x136, GamepadButton::LeftShoulder},  // BTN_TL
    KernelButton{0x137, GamepadButton::RightShoulder}, // BTN_TR
    KernelButton{0x13A, GamepadButton::Back},          // BTN_SELECT
    KernelButton{0x13B, GamepadButton::Start},         // BTN_START
    KernelButton{0x13C, GamepadButton::Guide},         // BTN_MODE
    KernelButton{0x13D, GamepadButton::LeftStick},     // BTN_THUMBL
    KernelButton{0x13E, GamepadButton::RightStick},    // BTN_THUMBR
    KernelButton{0x220, GamepadButton::DpadUp},        // BTN_DPAD_UP
    KernelButton{0x221, GamepadButton::DpadDown},      // BTN_DPAD_DOWN
    KernelButton{0x222, GamepadButton::DpadLeft},      // BTN_DPAD_LEFT
    KernelButton{0x223, GamepadButton::DpadRight},     // BTN_DPAD_RIGHT
};

struct KernelAxis {
    std::uint16_t code;
    GamepadAxis axis;
};
constexpr std::array kKernelAxes{
    KernelAxis{0x00, GamepadAxis::LeftX},        // ABS_X
    KernelAxis{0x01, GamepadAxis::LeftY},        // ABS_Y
    KernelAxis{0x03, GamepadAxis::RightX},       // ABS_RX
    KernelAxis{0x04, GamepadAxis::RightY},       // ABS_RY
    KernelAxis{0x02, GamepadAxis::LeftTrigger},  // ABS_Z
    KernelAxis{0x05, GamepadAxis::RightTrigger}, // ABS_RZ
};
constexpr std::uint16_t kBtnTl2 = 0x138;
constexpr std::uint16_t kBtnTr2 = 0x139;

void fillInfo(GamepadInfo& info, const EvdevDeviceDesc& desc) {
    const std::size_t length = std::min(desc.name.size(), info.name.size() - 1);
    std::copy_n(desc.name.begin(), length, info.name.begin());
    info.vendor = desc.vendor;
    info.product = desc.product;
    info.family = gamepadFamilyFromVendor(desc.vendor);
}

} // namespace

std::optional<EvdevGamepad> EvdevGamepad::create(const EvdevDeviceDesc& desc, const MappingDb& db) {
    EvdevGamepad pad;
    fillInfo(pad.info_, desc);
    pad.numberInputs(desc);
    const JoystickGuid guid =
        linuxJoystickGuid(desc.bus, desc.vendor, desc.product, desc.version, desc.name);
    if (const GamepadMapping* mapping = db.find(guid)) {
        pad.mapping_ = *mapping;
        pad.fromDatabase_ = true;
    } else if (pad.buttonIndex_[evdev::kBtnSouth] >= 0) {
        pad.mapping_ = pad.kernelMapping();
        pad.mapping_.guid = guid;
        pad.mapping_.name = desc.name;
    } else {
        return std::nullopt;
    }
    pad.resync(desc.pressed, desc.axes);
    return pad;
}

void EvdevGamepad::numberInputs(const EvdevDeviceDesc& desc) {
    // SDL numbering: buttons from BTN_JOYSTICK up to KEY_MAX, then BTN_MISC up to BTN_JOYSTICK;
    // axes in code order without the hat codes; one hat per ABS_HATn X/Y pair present.
    buttonIndex_.assign(evdev::kKeyMax + 1, -1);
    std::vector<bool> hasKey(evdev::kKeyMax + 1);
    for (const std::uint16_t code : desc.keys) {
        if (code <= evdev::kKeyMax) {
            hasKey[code] = true;
        }
    }
    std::int16_t buttons = 0;
    for (const auto& [first, end] :
         {std::pair<std::size_t, std::size_t>{evdev::kBtnJoystick, evdev::kKeyMax + 1U},
          std::pair<std::size_t, std::size_t>{evdev::kBtnMisc, evdev::kBtnJoystick}}) {
        for (std::size_t code = first; code < end; ++code) {
            if (hasKey[code]) {
                buttonIndex_[code] = buttons++;
            }
        }
    }
    axisIndex_.fill(-1);
    hatIndex_.fill(-1);
    std::array<bool, evdev::kAbsMax + 1> hasAbs{};
    for (const EvdevAbs& abs : desc.axes) {
        if (abs.code <= evdev::kAbsMax) {
            hasAbs.at(abs.code) = true;
            absRange_.at(abs.code) = {abs.minimum, abs.maximum};
        }
    }
    std::int8_t axes = 0;
    std::int8_t hats = 0;
    for (std::uint16_t code = 0; code <= evdev::kAbsMax; ++code) {
        const bool hat = code >= evdev::kAbsHat0X && code <= evdev::kAbsHat3Y;
        std::int8_t& hatSlot = hatIndex_.at(hat ? (code - evdev::kAbsHat0X) / 2U : 0);
        if (!hasAbs.at(code)) {
            continue;
        }
        if (!hat) {
            axisIndex_.at(code) = axes++;
        } else if (hatSlot < 0) {
            hatSlot = hats++;
        }
    }
    raw_.buttons.assign(static_cast<std::size_t>(buttons), 0);
    raw_.axes.assign(static_cast<std::size_t>(axes), 0.0F);
    raw_.hats.assign(static_cast<std::size_t>(hats), 0);
}

GamepadMapping EvdevGamepad::kernelMapping() const {
    GamepadMapping mapping;
    auto& elements = mapping.elements;
    const auto button = [this](std::uint16_t code) {
        return ButtonInput{static_cast<std::uint16_t>(buttonIndex_[code])};
    };
    for (const KernelButton& entry : kKernelButtons) {
        if (buttonIndex_[entry.code] >= 0) {
            elements.push_back({button(entry.code), entry.button});
        }
    }
    for (const KernelAxis& entry : kKernelAxes) {
        if (axisIndex_.at(entry.code) >= 0) {
            const auto index = static_cast<std::uint8_t>(axisIndex_.at(entry.code));
            elements.push_back({AxisInput{index, AxisRange::Full, false},
                                AxisOutput{entry.axis, AxisRange::Full}});
        }
    }
    // Digital triggers, for pads without analog ones.
    for (const auto& [code, axis] : {std::pair{kBtnTl2, GamepadAxis::LeftTrigger},
                                     std::pair{kBtnTr2, GamepadAxis::RightTrigger}}) {
        const bool analog = std::ranges::any_of(elements, [axis](const MappingElement& e) {
            const auto* output = std::get_if<AxisOutput>(&e.output);
            return output != nullptr && output->axis == axis;
        });
        if (!analog && buttonIndex_[code] >= 0) {
            elements.push_back({button(code), AxisOutput{axis, AxisRange::Full}});
        }
    }
    if (hatIndex_[0] >= 0) {
        const auto hat = static_cast<std::uint8_t>(hatIndex_[0]);
        elements.push_back({HatInput{hat, 1}, GamepadButton::DpadUp});
        elements.push_back({HatInput{hat, 2}, GamepadButton::DpadRight});
        elements.push_back({HatInput{hat, 4}, GamepadButton::DpadDown});
        elements.push_back({HatInput{hat, 8}, GamepadButton::DpadLeft});
    }
    return mapping;
}

void EvdevGamepad::setKey(std::uint16_t code, bool down) {
    if (code > evdev::kKeyMax || buttonIndex_[code] < 0) {
        return;
    }
    raw_.buttons[static_cast<std::size_t>(buttonIndex_[code])] = down ? 1 : 0;
}

void EvdevGamepad::setAbs(std::uint16_t code, std::int32_t value) {
    if (code > evdev::kAbsMax) {
        return;
    }
    if (code >= evdev::kAbsHat0X && code <= evdev::kAbsHat3Y) {
        const std::size_t slot = code - evdev::kAbsHat0X;
        const std::int8_t hat = hatIndex_.at(slot / 2);
        if (hat < 0) {
            return;
        }
        hatValue_.at(slot) = static_cast<std::int8_t>(std::clamp(value, -1, 1));
        const std::int8_t x = hatValue_.at(slot & ~std::size_t{1});
        const std::int8_t y = hatValue_.at(slot | 1U);
        raw_.hats[static_cast<std::size_t>(hat)] = static_cast<std::uint8_t>(
            (y < 0 ? 1U : 0U) | (x > 0 ? 2U : 0U) | (y > 0 ? 4U : 0U) | (x < 0 ? 8U : 0U));
        return;
    }
    const std::int8_t index = axisIndex_.at(code);
    if (index < 0) {
        return;
    }
    // SDL's scaling to [-32768, 32767] first, so a centered value of a symmetric range is
    // exactly 0, then to [-1, 1].
    const auto [minimum, maximum] = absRange_.at(code);
    float normalized = 0.0F;
    if (maximum > minimum) {
        const std::int64_t scaled =
            ((std::int64_t{value} - minimum) * 65535 / (std::int64_t{maximum} - minimum)) - 32768;
        normalized = std::clamp(static_cast<float>(scaled) / 32767.0F, -1.0F, 1.0F);
    }
    raw_.axes[static_cast<std::size_t>(index)] = normalized;
}

EvdevGamepad::Step EvdevGamepad::feed(const EvdevInput& input) {
    if (input.type == evdev::kEvSyn) {
        if (input.code == evdev::kSynDropped) {
            dropped_ = true;
            return Step::Pending;
        }
        if (input.code != evdev::kSynReport) {
            return Step::Pending;
        }
        // After SYN_DROPPED everything up to and including the next SYN_REPORT is stale.
        const bool resync = dropped_;
        dropped_ = false;
        return resync ? Step::Resync : Step::Frame;
    }
    if (dropped_) {
        return Step::Pending;
    }
    if (input.type == evdev::kEvKey) {
        setKey(input.code, input.value != 0);
    } else if (input.type == evdev::kEvAbs) {
        setAbs(input.code, input.value);
    }
    return Step::Pending;
}

void EvdevGamepad::resync(std::span<const std::uint16_t> pressed, std::span<const EvdevAbs> axes) {
    std::ranges::fill(raw_.buttons, 0);
    for (const std::uint16_t code : pressed) {
        setKey(code, true);
    }
    for (const EvdevAbs& abs : axes) {
        setAbs(abs.code, abs.value);
    }
}

} // namespace kagami::platform::detail
