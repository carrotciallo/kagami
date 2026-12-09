// SPDX-License-Identifier: Apache-2.0
// Linux gamepad backend (docs/input.md): libudev enumeration and hot-plug monitoring, evdev
// joysticks decoded through EvdevGamepad, and DualSense controllers read from hidraw. A
// controller that exposes both nodes is read from whichever appears first; both decoders yield
// the same layout.

#include "backends.hpp"
#include "gamepad_evdev.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <fcntl.h>
#include <libudev.h>
#include <linux/hidraw.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <ctime>
#include <memory>
#include <span>
#include <string>
#include <variant>

namespace kagami::platform::detail {
namespace {

struct UdevDeleter {
    void operator()(udev* u) const noexcept { udev_unref(u); }
    void operator()(udev_monitor* m) const noexcept { udev_monitor_unref(m); }
    void operator()(udev_enumerate* e) const noexcept { udev_enumerate_unref(e); }
    void operator()(udev_device* d) const noexcept { udev_device_unref(d); }
};
template <typename T>
using UdevPtr = std::unique_ptr<T, UdevDeleter>;

// POSIX calls are C varargs; these wrappers keep the one suppression per call shape.
template <typename T>
int deviceIoctl(int fd, unsigned long request, T* argument) noexcept {
    return ioctl(fd, request, argument); // NOLINT(cppcoreguidelines-pro-type-vararg): POSIX API
}
int openNode(const char* path, int access) noexcept {
    const auto flags =
        static_cast<unsigned>(access) | static_cast<unsigned>(O_NONBLOCK | O_CLOEXEC);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX API
    return open(path, static_cast<int>(flags));
}
void setNonBlocking(int fd) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX API
    const int flags = fcntl(fd, F_GETFL);
    const auto nonBlocking = static_cast<unsigned>(flags) | static_cast<unsigned>(O_NONBLOCK);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): POSIX API
    (void)fcntl(fd, F_SETFL, static_cast<int>(nonBlocking));
}

bool testBit(std::span<const std::uint8_t> bits, unsigned bit) noexcept {
    return bit / 8 < bits.size() && (bits[bit / 8] & (1U << (bit % 8))) != 0;
}

std::string_view property(udev_device* device, const char* name) noexcept {
    const char* value = udev_device_get_property_value(device, name);
    return value != nullptr ? std::string_view(value) : std::string_view();
}

/// The syspath of the HID device above `device`, or empty (e.g. xpad USB pads are not HID).
std::string hidParent(udev_device* device) {
    udev_device* parent = udev_device_get_parent_with_subsystem_devtype(device, "hid", nullptr);
    const char* path = parent != nullptr ? udev_device_get_syspath(parent) : nullptr;
    return path != nullptr ? std::string(path) : std::string();
}

/// Pressed keys and current axis values, read straight from the device.
void readState(int fd, std::span<const std::uint16_t> keys, std::vector<std::uint16_t>& pressed,
               std::vector<EvdevAbs>& axes) {
    std::array<std::uint8_t, (KEY_MAX / 8) + 1> keyState{};
    pressed.clear();
    if (deviceIoctl(fd, EVIOCGKEY(keyState.size()), keyState.data()) >= 0) {
        for (const std::uint16_t key : keys) {
            if (testBit(keyState, key)) {
                pressed.push_back(key);
            }
        }
    }
    for (EvdevAbs& abs : axes) {
        input_absinfo info{};
        if (deviceIoctl(fd, EVIOCGABS(abs.code), &info) >= 0) {
            abs = {abs.code, info.value, info.minimum, info.maximum};
        }
    }
}

std::optional<EvdevDeviceDesc> describe(int fd) {
    EvdevDeviceDesc desc;
    input_id id{};
    std::array<char, 128> name{};
    std::array<std::uint8_t, (KEY_MAX / 8) + 1> keyBits{};
    std::array<std::uint8_t, (ABS_MAX / 8) + 1> absBits{};
    if (deviceIoctl(fd, EVIOCGID, &id) < 0 ||
        deviceIoctl(fd, EVIOCGNAME(name.size() - 1), name.data()) < 0 ||
        deviceIoctl(fd, EVIOCGBIT(EV_KEY, keyBits.size()), keyBits.data()) < 0 ||
        deviceIoctl(fd, EVIOCGBIT(EV_ABS, absBits.size()), absBits.data()) < 0) {
        return std::nullopt;
    }
    desc.name = name.data();
    desc.bus = id.bustype;
    desc.vendor = id.vendor;
    desc.product = id.product;
    desc.version = id.version;
    for (unsigned code = 0; code <= KEY_MAX; ++code) {
        if (testBit(keyBits, code)) {
            desc.keys.push_back(static_cast<std::uint16_t>(code));
        }
    }
    for (unsigned code = 0; code <= ABS_MAX; ++code) {
        if (testBit(absBits, code)) {
            desc.axes.push_back(EvdevAbs{.code = static_cast<std::uint16_t>(code)});
        }
    }
    readState(fd, desc.keys, desc.pressed, desc.axes);
    return desc;
}

struct DualSenseReader {};

class LinuxGamepads final : public Gamepads {
public:
    LinuxGamepads(UdevPtr<udev> context, UdevPtr<udev_monitor> monitor)
        : udev_(std::move(context)), monitor_(std::move(monitor)) {}
    LinuxGamepads(const LinuxGamepads&) = delete;
    LinuxGamepads& operator=(const LinuxGamepads&) = delete;
    LinuxGamepads(LinuxGamepads&&) = delete;
    LinuxGamepads& operator=(LinuxGamepads&&) = delete;
    ~LinuxGamepads() override {
        for (const Device& device : devices_) {
            close(device.fd);
        }
    }

    void poll(std::vector<GamepadEvent>& out) override {
        if (!enumerated_) {
            enumerated_ = true;
            enumerate(out);
        }
        while (monitor_ != nullptr) {
            const UdevPtr<udev_device> device(udev_monitor_receive_device(monitor_.get()));
            if (device == nullptr) {
                break;
            }
            const std::string_view action = udev_device_get_action(device.get()) != nullptr
                                                ? udev_device_get_action(device.get())
                                                : "";
            if (action == "add") {
                add(device.get(), out);
            } else if (action == "remove") {
                remove(udev_device_get_devnum(device.get()), out);
            }
        }
        for (std::size_t i = 0; i < devices_.size();) {
            // read() may remove the device; only advance past devices still present.
            const std::uint64_t key = devices_[i].key;
            read(devices_[i], out);
            i += (i < devices_.size() && devices_[i].key == key) ? 1U : 0U;
        }
    }

private:
    struct Device {
        std::uint64_t key = 0; ///< dev_t of the node.
        std::string hidParent;
        int fd = -1;
        std::variant<EvdevGamepad, DualSenseReader> decoder;
    };

    void enumerate(std::vector<GamepadEvent>& out) {
        // hidraw first, so DualSense controllers are read through it when it can be opened.
        for (const char* subsystem : {"hidraw", "input"}) {
            const UdevPtr<udev_enumerate> enumeration(udev_enumerate_new(udev_.get()));
            udev_enumerate_add_match_subsystem(enumeration.get(), subsystem);
            udev_enumerate_scan_devices(enumeration.get());
            udev_list_entry* entry = nullptr;
            udev_list_entry_foreach(entry, udev_enumerate_get_list_entry(enumeration.get())) {
                const UdevPtr<udev_device> device(
                    udev_device_new_from_syspath(udev_.get(), udev_list_entry_get_name(entry)));
                if (device != nullptr) {
                    add(device.get(), out);
                }
            }
        }
    }

    void add(udev_device* device, std::vector<GamepadEvent>& out) {
        const char* node = udev_device_get_devnode(device);
        const char* subsystem = udev_device_get_subsystem(device);
        if (node == nullptr || subsystem == nullptr) {
            return;
        }
        const std::uint64_t key = udev_device_get_devnum(device);
        std::string parent = hidParent(device);
        for (const Device& open : devices_) {
            if (open.key == key || (!parent.empty() && open.hidParent == parent)) {
                return; // Already read through this or another node of the same controller.
            }
        }
        const std::string_view kind = subsystem;
        const char* sysname = udev_device_get_sysname(device);
        if (kind == "input" && property(device, "ID_INPUT_JOYSTICK") == "1" && sysname != nullptr &&
            std::string_view(sysname).starts_with("event")) {
            addEvdev(key, std::move(parent), node, out);
        } else if (kind == "hidraw") {
            addHidraw(key, std::move(parent), node, out);
        }
    }

    void addEvdev(std::uint64_t key, std::string parent, const char* node,
                  std::vector<GamepadEvent>& out) {
        const int fd = openNode(node, O_RDONLY);
        if (fd < 0) {
            logInfo("gamepad: cannot open {} (errno {}); skipped", node, errno);
            return;
        }
        int clock = CLOCK_MONOTONIC; // Event times on platform::monotonicNanoseconds()'s clock.
        auto desc = deviceIoctl(fd, EVIOCSCLOCKID, &clock) >= 0 ? describe(fd) : std::nullopt;
        auto pad = desc ? EvdevGamepad::create(*desc, MappingDb::builtin()) : std::nullopt;
        if (!pad) {
            close(fd);
            return;
        }
        logInfo("gamepad: {} ({}) on {}", desc->name,
                pad->fromDatabase() ? "SDL_GameControllerDB" : "kernel layout", node);
        hub_.connect(key, pad->info(), pad->state(), monotonicNanoseconds(), out);
        devices_.push_back(Device{key, std::move(parent), fd, std::move(*pad)});
    }

    void addHidraw(std::uint64_t key, std::string parent, const char* node,
                   std::vector<GamepadEvent>& out) {
        // Read-write for the feature report below; read-only still yields USB reports.
        int fd = openNode(node, O_RDWR);
        if (fd < 0) {
            fd = openNode(node, O_RDONLY);
        }
        hidraw_devinfo info{};
        if (fd < 0 || deviceIoctl(fd, HIDIOCGRAWINFO, &info) < 0 ||
            !isDualSense(static_cast<std::uint16_t>(info.vendor),
                         static_cast<std::uint16_t>(info.product))) {
            if (fd >= 0) {
                close(fd);
            }
            return;
        }
        if (info.bustype == BUS_BLUETOOTH) {
            // Reading the calibration feature report switches Bluetooth input to full reports.
            std::array<std::uint8_t, 41> feature{0x05};
            (void)deviceIoctl(fd, HIDIOCGFEATURE(feature.size()), feature.data());
        }
        GamepadInfo gamepad{.vendor = static_cast<std::uint16_t>(info.vendor),
                            .product = static_cast<std::uint16_t>(info.product),
                            .family = GamepadFamily::PlayStation};
        (void)deviceIoctl(fd, HIDIOCGRAWNAME(gamepad.name.size() - 1), gamepad.name.data());
        logInfo("gamepad: {} (hidraw) on {}", gamepad.name.data(), node);
        hub_.connect(key, gamepad, GamepadState{}, monotonicNanoseconds(), out);
        devices_.push_back(Device{key, std::move(parent), fd, DualSenseReader{}});
    }

    void remove(std::uint64_t key, std::vector<GamepadEvent>& out) {
        const auto device = std::ranges::find(devices_, key, &Device::key);
        if (device == devices_.end()) {
            return;
        }
        close(device->fd);
        devices_.erase(device);
        hub_.disconnect(key, monotonicNanoseconds(), out);
    }

    void read(Device& device, std::vector<GamepadEvent>& out) {
        std::visit([&](auto& decoder) { readFrom(device, decoder, out); }, device.decoder);
    }

    void readFrom(Device& device, EvdevGamepad& pad, std::vector<GamepadEvent>& out) {
        std::array<input_event, 64> events{};
        for (;;) {
            const ssize_t bytes = ::read(device.fd, events.data(), sizeof(events));
            if (bytes <= 0) {
                if (bytes < 0 && errno == ENODEV) {
                    remove(device.key, out); // Unplugged before udev's remove arrived.
                }
                return;
            }
            const std::uint64_t now = monotonicNanoseconds();
            for (const input_event& event :
                 std::span(events).first(static_cast<std::size_t>(bytes) / sizeof(input_event))) {
                const auto step = pad.feed({event.type, event.code, event.value});
                if (step == EvdevGamepad::Step::Pending) {
                    continue;
                }
                if (step == EvdevGamepad::Step::Resync) {
                    if (const auto desc = describe(device.fd)) {
                        pad.resync(desc->pressed, desc->axes);
                    }
                }
                const auto stamp =
                    (static_cast<std::uint64_t>(event.input_event_sec) * 1'000'000'000U) +
                    (static_cast<std::uint64_t>(event.input_event_usec) * 1'000U);
                hub_.update(device.key, pad.state(), plausibleTimestamp(stamp, now), out);
            }
        }
    }

    void readFrom(Device& device, DualSenseReader& /*reader*/, std::vector<GamepadEvent>& out) {
        std::array<std::uint8_t, 128> report{};
        for (;;) {
            const ssize_t bytes = ::read(device.fd, report.data(), report.size());
            if (bytes <= 0) {
                // hidraw reports an unplugged device as EIO (evdev uses ENODEV).
                if (bytes < 0 && (errno == ENODEV || errno == EIO)) {
                    remove(device.key, out);
                }
                return;
            }
            if (const auto state = decodeDualSenseReport(
                    std::span(report).first(static_cast<std::size_t>(bytes)))) {
                hub_.update(device.key, *state, monotonicNanoseconds(), out);
            }
        }
    }

    UdevPtr<udev> udev_;
    UdevPtr<udev_monitor> monitor_; ///< Null when hot-plug notifications are unavailable.
    std::vector<Device> devices_;
    GamepadHub hub_;
    bool enumerated_ = false;
};

} // namespace

Result<std::unique_ptr<Gamepads>> createLinuxGamepads() {
    UdevPtr<udev> context(udev_new());
    if (context == nullptr) {
        return makeError(ErrorCode::Platform, "udev_new failed");
    }
    UdevPtr<udev_monitor> monitor(udev_monitor_new_from_netlink(context.get(), "udev"));
    if (monitor != nullptr &&
        (udev_monitor_filter_add_match_subsystem_devtype(monitor.get(), "input", nullptr) < 0 ||
         udev_monitor_filter_add_match_subsystem_devtype(monitor.get(), "hidraw", nullptr) < 0 ||
         udev_monitor_enable_receiving(monitor.get()) < 0)) {
        monitor.reset();
    }
    if (monitor == nullptr) {
        logWarn("gamepad: no udev monitor; controllers plugged in later are not detected");
    } else {
        setNonBlocking(udev_monitor_get_fd(monitor.get()));
    }
    return std::make_unique<LinuxGamepads>(std::move(context), std::move(monitor));
}

} // namespace kagami::platform::detail
