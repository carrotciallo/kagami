// SPDX-License-Identifier: Apache-2.0
#include "backends.hpp"

#include <kagami/platform/gamepad.hpp>

namespace kagami::platform {

GamepadFamily gamepadFamilyFromVendor(std::uint16_t vendor) noexcept {
    constexpr std::uint16_t kMicrosoft = 0x045E;
    constexpr std::uint16_t kSony = 0x054C;
    constexpr std::uint16_t kNintendo = 0x057E;
    switch (vendor) {
    case kMicrosoft:
        return GamepadFamily::Xbox;
    case kSony:
        return GamepadFamily::PlayStation;
    case kNintendo:
        return GamepadFamily::Nintendo;
    default:
        return GamepadFamily::Generic;
    }
}

Result<std::unique_ptr<Gamepads>> Gamepads::create() {
#ifdef _WIN32
    return detail::createXInputGamepads();
#else
    return detail::createLinuxGamepads();
#endif
}

} // namespace kagami::platform
