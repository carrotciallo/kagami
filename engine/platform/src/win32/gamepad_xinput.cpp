// SPDX-License-Identifier: Apache-2.0
// Windows gamepad backend (docs/input.md): XInput, loaded at runtime (xinput1_4.dll, then
// xinput9_1_0.dll), polled for its four slots. Empty slots are probed once per second, because
// XInputGetState on an empty slot is slow. GameInput is tracked debt.

#include "backends.hpp"
#include "gamepad_mapping.hpp"

#include <kagami/platform/system.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <array>
#include <memory>

namespace kagami::platform::detail {

std::span<const std::string_view> builtinGamepadDbLines() noexcept {
    return {}; // XInput reports one fixed layout.
}

namespace {

using GetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

constexpr std::uint64_t kProbeIntervalNs = 1'000'000'000;
constexpr std::uint64_t kSlots = XUSER_MAX_COUNT;

struct XInputButton {
    WORD mask;
    GamepadButton button;
};
constexpr std::array kButtons{
    XInputButton{XINPUT_GAMEPAD_A, GamepadButton::South},
    XInputButton{XINPUT_GAMEPAD_B, GamepadButton::East},
    XInputButton{XINPUT_GAMEPAD_X, GamepadButton::West},
    XInputButton{XINPUT_GAMEPAD_Y, GamepadButton::North},
    XInputButton{XINPUT_GAMEPAD_BACK, GamepadButton::Back},
    XInputButton{XINPUT_GAMEPAD_START, GamepadButton::Start},
    XInputButton{XINPUT_GAMEPAD_LEFT_THUMB, GamepadButton::LeftStick},
    XInputButton{XINPUT_GAMEPAD_RIGHT_THUMB, GamepadButton::RightStick},
    XInputButton{XINPUT_GAMEPAD_LEFT_SHOULDER, GamepadButton::LeftShoulder},
    XInputButton{XINPUT_GAMEPAD_RIGHT_SHOULDER, GamepadButton::RightShoulder},
    XInputButton{XINPUT_GAMEPAD_DPAD_UP, GamepadButton::DpadUp},
    XInputButton{XINPUT_GAMEPAD_DPAD_DOWN, GamepadButton::DpadDown},
    XInputButton{XINPUT_GAMEPAD_DPAD_LEFT, GamepadButton::DpadLeft},
    XInputButton{XINPUT_GAMEPAD_DPAD_RIGHT, GamepadButton::DpadRight},
};

float stick(SHORT value) noexcept {
    return std::max(static_cast<float>(value) / 32767.0F, -1.0F);
}

/// XInput's Y axes already grow upward, as gamepad.hpp's do.
GamepadState toState(const XINPUT_GAMEPAD& pad) noexcept {
    GamepadState state;
    for (const XInputButton& entry : kButtons) {
        state.buttons.set(static_cast<std::size_t>(entry.button), (pad.wButtons & entry.mask) != 0);
    }
    state.axes = {stick(pad.sThumbLX),
                  stick(pad.sThumbLY),
                  stick(pad.sThumbRX),
                  stick(pad.sThumbRY),
                  static_cast<float>(pad.bLeftTrigger) / 255.0F,
                  static_cast<float>(pad.bRightTrigger) / 255.0F};
    return state;
}

class XInputGamepads final : public Gamepads {
public:
    XInputGamepads(HMODULE library, GetStateFn getState) : library_(library), getState_(getState) {}
    XInputGamepads(const XInputGamepads&) = delete;
    XInputGamepads& operator=(const XInputGamepads&) = delete;
    XInputGamepads(XInputGamepads&&) = delete;
    XInputGamepads& operator=(XInputGamepads&&) = delete;
    ~XInputGamepads() override { FreeLibrary(library_); }

    void poll(std::vector<GamepadEvent>& out) override {
        const std::uint64_t now = monotonicNanoseconds();
        const bool probe = now - lastProbeNs_ >= kProbeIntervalNs || lastProbeNs_ == 0;
        if (probe) {
            lastProbeNs_ = now;
        }
        for (DWORD slot = 0; slot < kSlots; ++slot) {
            const bool connected = hub_.connected(slot);
            if (!connected && !probe) {
                continue;
            }
            XINPUT_STATE state{};
            if (getState_(slot, &state) != ERROR_SUCCESS) {
                hub_.disconnect(slot, now, out);
                continue;
            }
            const GamepadState mapped = toState(state.Gamepad);
            if (connected) {
                hub_.update(slot, mapped, now, out);
                continue;
            }
            GamepadInfo info{.vendor = 0x045E, .product = 0, .family = GamepadFamily::Xbox};
            constexpr std::string_view kName = "XInput Controller";
            std::ranges::copy(kName, info.name.begin());
            hub_.connect(slot, info, mapped, now, out);
        }
    }

private:
    HMODULE library_;
    GetStateFn getState_;
    GamepadHub hub_;
    std::uint64_t lastProbeNs_ = 0;
};

} // namespace

Result<std::unique_ptr<Gamepads>> createXInputGamepads() {
    for (const wchar_t* name : {L"xinput1_4.dll", L"xinput9_1_0.dll"}) {
        HMODULE library = LoadLibraryW(name);
        if (library == nullptr) {
            continue;
        }
        // Through void*: a direct FARPROC cast trips -Wcast-function-type.
        // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast): GetProcAddress result
        const auto getState = reinterpret_cast<GetStateFn>(
            reinterpret_cast<void*>(GetProcAddress(library, "XInputGetState")));
        // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
        if (getState != nullptr) {
            return std::make_unique<XInputGamepads>(library, getState);
        }
        FreeLibrary(library);
    }
    return makeError(ErrorCode::Unsupported, "no XInput DLL found");
}

} // namespace kagami::platform::detail
