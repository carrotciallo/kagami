// SPDX-License-Identifier: Apache-2.0
// Opt-in (`ctest -L live`): drives the real Linux gamepad backend (libudev enumeration and
// hot-plug, evdev reads) with a virtual uinput gamepad. The device is visible to the whole
// session while the test runs, so it is not part of the default suite. Skips (77) without
// write access to /dev/uinput.
#include <kagami/platform/gamepad.hpp>
#include <kagami/platform/system.hpp>

#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <functional>
#include <iterator>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

namespace platform = kagami::platform;

namespace {

int fail(const char* what) {
    static_cast<void>(std::fputs("gamepad_uinput_test: ", stderr));
    static_cast<void>(std::fputs(what, stderr));
    static_cast<void>(std::fputs("\n", stderr));
    return 1;
}

template <typename T>
int control(int fd, unsigned long request, T argument) {
    return ioctl(fd, request, argument); // NOLINT(cppcoreguidelines-pro-type-vararg): POSIX API
}

void emit(int fd, std::uint16_t type, std::uint16_t code, std::int32_t value) {
    input_event event{};
    event.type = type;
    event.code = code;
    event.value = value;
    // A short write would only make the backend checks below fail; report it here instead.
    if (write(fd, &event, sizeof(event)) != static_cast<ssize_t>(sizeof(event))) {
        std::perror("uinput write");
    }
}

/// Polls until `done` holds for one of the collected events (bounded: 3 s).
bool pollUntil(platform::Gamepads& pads, std::vector<platform::GamepadEvent>& events,
               const std::function<bool(const platform::GamepadEvent&)>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        const std::size_t first = events.size();
        pads.poll(events);
        for (std::size_t i = first; i < events.size(); ++i) {
            if (done(events[i])) {
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

} // namespace

int main() {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX API
    const int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        static_cast<void>(std::puts("skipped: no write access to /dev/uinput"));
        return 77;
    }
    auto pads = platform::Gamepads::create();
    if (!pads) {
        return fail("Gamepads::create failed");
    }
    std::vector<platform::GamepadEvent> events;
    (*pads)->poll(events); // Enumerate what is already attached.
    events.clear();

    control(fd, UI_SET_EVBIT, EV_KEY);
    control(fd, UI_SET_EVBIT, EV_ABS);
    for (const int key : {BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST, BTN_TL, BTN_TR, BTN_SELECT,
                          BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR}) {
        control(fd, UI_SET_KEYBIT, key);
    }
    uinput_setup setup{};
    setup.id = {.bustype = BUS_USB, .vendor = 0x1209, .product = 0x4B47, .version = 1};
    constexpr std::string_view kName = "Kagami uinput test pad";
    std::ranges::copy(kName, std::begin(setup.name));
    for (const int axis : {ABS_X, ABS_Y, ABS_RX, ABS_RY}) {
        uinput_abs_setup abs{};
        abs.code = static_cast<std::uint16_t>(axis);
        abs.absinfo.minimum = -32768;
        abs.absinfo.maximum = 32767;
        control(fd, UI_ABS_SETUP, &abs);
    }
    if (control(fd, UI_DEV_SETUP, &setup) < 0 || control(fd, UI_DEV_CREATE, 0) < 0) {
        close(fd);
        return fail("uinput device creation failed");
    }

    std::uint32_t id = 0;
    const bool connected = pollUntil(**pads, events, [&](const platform::GamepadEvent& e) {
        const auto* c = std::get_if<platform::GamepadConnectedEvent>(&e.payload);
        id = c != nullptr ? c->id : id;
        return c != nullptr && c->info.vendor == 0x1209;
    });
    emit(fd, EV_KEY, BTN_SOUTH, 1);
    emit(fd, EV_ABS, ABS_Y, -32768);
    emit(fd, EV_SYN, SYN_REPORT, 0);
    const std::uint64_t before = platform::monotonicNanoseconds();
    const bool pressed =
        connected && pollUntil(**pads, events, [&](const platform::GamepadEvent& e) {
            const auto* b = std::get_if<platform::GamepadButtonEvent>(&e.payload);
            return b != nullptr && b->id == id && b->button == platform::GamepadButton::South &&
                   b->pressed && e.timestampNs + 1'000'000'000U >= before;
        });
    control(fd, UI_DEV_DESTROY, 0);
    close(fd);
    const bool disconnected =
        connected && pollUntil(**pads, events, [&](const platform::GamepadEvent& e) {
            const auto* d = std::get_if<platform::GamepadDisconnectedEvent>(&e.payload);
            return d != nullptr && d->id == id;
        });
    if (!connected) {
        return fail("no hot-plug connection");
    }
    if (!pressed) {
        return fail("no button event");
    }
    if (!disconnected) {
        return fail("no disconnection");
    }
    static_cast<void>(std::puts("uinput gamepad: connected, pressed, disconnected"));
    return 0;
}
