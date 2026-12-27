// SPDX-License-Identifier: Apache-2.0
// Wayland seat input: keyboard + xkbcommon keymaps, pointer/scroll events, input-timestamps,
// cursor-shape, and relative pointer + pointer constraints for mouse-look.

#include "linux/wayland_helpers.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <cursor-shape-v1-client-protocol.h>
#include <input-timestamps-unstable-v1-client-protocol.h>
#include <pointer-constraints-unstable-v1-client-protocol.h>
#include <relative-pointer-unstable-v1-client-protocol.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <system_error>
#include <utility>

namespace kagami::platform::detail {
namespace {

constexpr std::uint32_t kBtnLeft = 0x110;
constexpr std::uint32_t kBtnRight = 0x111;
constexpr std::uint32_t kBtnMiddle = 0x112;
constexpr std::uint32_t kBtnSide = 0x113;
constexpr std::uint32_t kBtnExtra = 0x114;

MouseButton mouseButtonFromLinux(std::uint32_t button) noexcept {
    switch (button) {
    case kBtnLeft:
        return MouseButton::Left;
    case kBtnRight:
        return MouseButton::Right;
    case kBtnMiddle:
        return MouseButton::Middle;
    case kBtnSide:
        return MouseButton::Back;
    case kBtnExtra:
        return MouseButton::Forward;
    default:
        return MouseButton::Other;
    }
}

/// xkb keycodes are evdev codes with this offset.
constexpr std::uint32_t kXkbOffset = 8;

/// Continuous wl_pointer axis units per wheel notch (libinput's default).
constexpr double kAxisUnitsPerNotch = 15.0;

wp_cursor_shape_device_v1_shape protocolShape(CursorShape shape) noexcept {
    switch (shape) {
    case CursorShape::Arrow:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    case CursorShape::Text:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;
    case CursorShape::ResizeHorizontal:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE;
    case CursorShape::ResizeVertical:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE;
    case CursorShape::ResizeCorner:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE;
    case CursorShape::NotAllowed:
        return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED;
    }
    std::unreachable();
}

std::uint64_t timestampFromParts(std::uint32_t secHi, std::uint32_t secLo,
                                 std::uint32_t nsec) noexcept {
    const std::uint64_t seconds = (std::uint64_t{secHi} << 32U) | secLo;
    return (seconds * 1'000'000'000ULL) + nsec;
}

} // namespace

void WaylandWindow::onSeatCapabilities(std::uint32_t capabilities) {
    const bool hasKeyboard = (capabilities & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
    if (hasKeyboard && keyboard_ == nullptr) {
        attachKeyboard();
    } else if (!hasKeyboard && keyboard_ != nullptr) {
        destroyIf(keyboardTimestamps_, zwp_input_timestamps_v1_destroy);
        releaseKeyboard();
    }
    const bool hasPointer = (capabilities & WL_SEAT_CAPABILITY_POINTER) != 0;
    if (hasPointer && pointer_ == nullptr) {
        attachPointer();
    } else if (!hasPointer && pointer_ != nullptr) {
        releasePointerLock();
        destroyIf(cursorShapeDevice_, wp_cursor_shape_device_v1_destroy);
        destroyIf(pointerTimestamps_, zwp_input_timestamps_v1_destroy);
        releasePointer();
    }
}

void WaylandWindow::attachKeyboard() {
    static constexpr zwp_input_timestamps_v1_listener kKeyboardTimestampListener{
        .timestamp =
            [](void* data, zwp_input_timestamps_v1*, std::uint32_t hi, std::uint32_t lo,
               std::uint32_t nsec) {
                self(data)->pendingKeyboardTimestamp_ = timestampFromParts(hi, lo, nsec);
            },
    };
    static constexpr wl_keyboard_listener kKeyboardListener{
        .keymap = [](void* data, wl_keyboard*, std::uint32_t format, std::int32_t fd,
                     std::uint32_t size) { self(data)->onKeymap(format, fd, size); },
        .enter =
            [](void* data, wl_keyboard*, std::uint32_t serial, wl_surface* surface, wl_array*) {
                if (surface == self(data)->surface_) {
                    self(data)->inputSerial_ = serial;
                    self(data)->keyboardFocused_ = true;
                    self(data)->push(FocusEvent{true});
                }
            },
        .leave =
            [](void* data, wl_keyboard*, std::uint32_t, wl_surface* surface) {
                if (surface == self(data)->surface_) {
                    self(data)->keyboardFocused_ = false;
                    self(data)->repeatKey_ = 0;
                    if (self(data)->composeState_ != nullptr) {
                        xkb_compose_state_reset(self(data)->composeState_);
                    }
                    self(data)->push(FocusEvent{false});
                }
            },
        .key =
            [](void* data, wl_keyboard*, std::uint32_t serial, std::uint32_t, std::uint32_t key,
               std::uint32_t state) {
                self(data)->inputSerial_ = serial;
                self(data)->onKey(key, state != WL_KEYBOARD_KEY_STATE_RELEASED);
            },
        .modifiers =
            [](void* data, wl_keyboard*, std::uint32_t, std::uint32_t depressed,
               std::uint32_t latched, std::uint32_t locked, std::uint32_t group) {
                if (self(data)->xkbState_ != nullptr) {
                    xkb_state_update_mask(self(data)->xkbState_, depressed, latched, locked, 0, 0,
                                          group);
                }
            },
        .repeat_info =
            [](void* data, wl_keyboard*, std::int32_t rate, std::int32_t delay) {
                WaylandWindow* window = self(data);
                window->repeatKey_ = 0;
                window->repeatIntervalNs_ =
                    rate > 0 ? std::uint64_t{1'000'000'000} / static_cast<std::uint64_t>(rate) : 0;
                window->repeatDelayNs_ =
                    static_cast<std::uint64_t>(std::max(delay, 0)) * std::uint64_t{1'000'000};
            },
    };
    keyboard_ = wl_seat_get_keyboard(seat_);
    wl_keyboard_add_listener(keyboard_, &kKeyboardListener, this);
    if (timestampsManager_ != nullptr) {
        keyboardTimestamps_ =
            zwp_input_timestamps_manager_v1_get_keyboard_timestamps(timestampsManager_, keyboard_);
        zwp_input_timestamps_v1_add_listener(keyboardTimestamps_, &kKeyboardTimestampListener,
                                             this);
    }
}

void WaylandWindow::attachPointer() {
    static constexpr zwp_input_timestamps_v1_listener kPointerTimestampListener{
        .timestamp =
            [](void* data, zwp_input_timestamps_v1*, std::uint32_t hi, std::uint32_t lo,
               std::uint32_t nsec) {
                self(data)->pendingPointerTimestamp_ = timestampFromParts(hi, lo, nsec);
            },
    };
    // Built by assignment: wl_pointer_listener gains members with newer libwayland releases,
    // and events beyond the bound version (7) are never sent.
    static const wl_pointer_listener kPointerListener = [] {
        wl_pointer_listener listener{};
        listener.enter = [](void* data, wl_pointer*, std::uint32_t serial, wl_surface* surface,
                            wl_fixed_t x, wl_fixed_t y) {
            if (surface == self(data)->surface_) {
                self(data)->onPointerEnter(serial, wl_fixed_to_double(x), wl_fixed_to_double(y));
            }
        };
        // Pointer events reach every wl_pointer of this client, including while the pointer is
        // over libdecor's decoration surfaces, so everything below is gated on our focus.
        // input-timestamps precede motion, button, axis and axis_stop (not enter): each of those
        // consumes the pending timestamp even when the event itself is dropped.
        listener.leave = [](void* data, wl_pointer*, std::uint32_t, wl_surface* surface) {
            if (surface == self(data)->surface_) {
                self(data)->onPointerLeave();
            }
        };
        listener.motion = [](void* data, wl_pointer*, std::uint32_t, wl_fixed_t x, wl_fixed_t y) {
            self(data)->onPointerMotion(wl_fixed_to_double(x), wl_fixed_to_double(y));
        };
        listener.button = [](void* data, wl_pointer*, std::uint32_t serial, std::uint32_t,
                             std::uint32_t button, std::uint32_t state) {
            self(data)->inputSerial_ = serial;
            self(data)->onPointerButton(button, state == WL_POINTER_BUTTON_STATE_PRESSED);
        };
        listener.axis = [](void* data, wl_pointer*, std::uint32_t, std::uint32_t axis,
                           wl_fixed_t value) {
            self(data)->onPointerAxis(axis == WL_POINTER_AXIS_VERTICAL_SCROLL,
                                      wl_fixed_to_double(value) / kAxisUnitsPerNotch);
        };
        listener.frame = [](void* data, wl_pointer*) { self(data)->onScrollFrame(); };
        listener.axis_source = [](void*, wl_pointer*, std::uint32_t) {};
        listener.axis_stop = [](void* data, wl_pointer*, std::uint32_t, std::uint32_t) {
            self(data)->pendingPointerTimestamp_ = 0;
        };
        listener.axis_discrete = [](void* data, wl_pointer*, std::uint32_t axis,
                                    std::int32_t discrete) {
            WaylandWindow* window = self(data);
            if (window->pointerFocused_) {
                (axis == WL_POINTER_AXIS_VERTICAL_SCROLL ? window->scrollDiscreteY_
                                                         : window->scrollDiscreteX_) += discrete;
            }
        };
        return listener;
    }();

    pointer_ = wl_seat_get_pointer(seat_);
    wl_pointer_add_listener(pointer_, &kPointerListener, this);
    if (timestampsManager_ != nullptr) {
        pointerTimestamps_ =
            zwp_input_timestamps_manager_v1_get_pointer_timestamps(timestampsManager_, pointer_);
        zwp_input_timestamps_v1_add_listener(pointerTimestamps_, &kPointerTimestampListener, this);
    }
    if (cursorShapeManager_ != nullptr) {
        cursorShapeDevice_ = wp_cursor_shape_manager_v1_get_pointer(cursorShapeManager_, pointer_);
    }
}

void WaylandWindow::createComposeState() {
    const char* locale = "C";
    for (const char* name : {"LC_ALL", "LC_CTYPE", "LANG"}) {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the engine never modifies its environment
        if (const char* value = std::getenv(name); value != nullptr && *value != '\0') {
            locale = value;
            break;
        }
    }
    composeTable_ =
        xkb_compose_table_new_from_locale(xkbContext_, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (composeTable_ != nullptr) {
        composeState_ = xkb_compose_state_new(composeTable_, XKB_COMPOSE_STATE_NO_FLAGS);
    }
}

void WaylandWindow::onKeymap(std::uint32_t format, int fd, std::uint32_t size) {
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        return;
    }
    void* mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) {
        logWarn("cannot map the Wayland keymap: {}",
                std::error_code(errno, std::generic_category()).message());
        return;
    }
    xkb_keymap* keymap =
        xkb_keymap_new_from_string(xkbContext_, static_cast<const char*>(mapped),
                                   XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(mapped, size);
    if (keymap == nullptr) {
        logWarn("cannot compile the Wayland keymap");
        return;
    }
    repeatKey_ = 0;
    if (xkbState_ != nullptr) {
        xkb_state_unref(xkbState_);
    }
    if (keymap_ != nullptr) {
        xkb_keymap_unref(keymap_);
    }
    keymap_ = keymap;
    xkbState_ = xkb_state_new(keymap_);
}

void WaylandWindow::onKey(std::uint32_t key, bool pressed) {
    const std::uint64_t timestamp = takeTimestamp(pendingKeyboardTimestamp_);
    if (keyboardFocused_) {
        emitKey(timestamp, key, pressed);
    }
}

void WaylandWindow::emitKey(std::uint64_t timestamp, std::uint32_t key, bool pressed) {
    pending_.push_back(
        WindowEvent{timestamp, KeyEvent{keyCodeFromEvdev(key), key, pressed, labelOf(key)}});
    if (!pressed) {
        if (key == repeatKey_) {
            repeatKey_ = 0;
        }
        return;
    }
    // Only keys not consumed by the compositor/IME reach wl_keyboard.
    if (xkbState_ == nullptr) {
        return;
    }
    const std::optional<TextEvent> text = textOf(key);
    if (text) {
        pending_.push_back(WindowEvent{timestamp, *text});
    }
    if (repeatIntervalNs_ != 0 && xkb_keymap_key_repeats(keymap_, key + kXkbOffset) != 0) {
        repeatKey_ = key;
        repeatNextNs_ = timestamp + repeatDelayNs_;
        repeatText_ = text;
    }
}

KeyCode WaylandWindow::labelOf(std::uint32_t key) const {
    const KeyCode physical = keyCodeFromEvdev(key);
    if (keymap_ == nullptr) {
        return physical;
    }
    const xkb_keycode_t code = key + kXkbOffset;
    const xkb_keysym_t* symbols = nullptr;
    const int count = xkb_keymap_key_get_syms_by_level(
        keymap_, code, xkb_state_key_get_layout(xkbState_, code), 0, &symbols);
    const KeyCode label =
        count == 1 ? keyCodeFromLabel(xkb_keysym_to_utf32(*symbols)) : KeyCode::Unknown;
    // The keypad types digits too, but is not the row of digits.
    const bool types = physical != KeyCode::Unknown && physical < KeyCode::CapsLock;
    return types && label != KeyCode::Unknown ? label : physical;
}

std::optional<TextEvent> WaylandWindow::textOf(std::uint32_t key) {
    const xkb_keycode_t code = key + kXkbOffset;
    TextEvent text;
    int length = 0;
    const bool fed =
        composeState_ != nullptr &&
        xkb_compose_state_feed(composeState_, xkb_state_key_get_one_sym(xkbState_, code)) ==
            XKB_COMPOSE_FEED_ACCEPTED;
    const xkb_compose_status status =
        fed ? xkb_compose_state_get_status(composeState_) : XKB_COMPOSE_NOTHING;
    if (status == XKB_COMPOSE_COMPOSING || status == XKB_COMPOSE_CANCELLED) {
        return std::nullopt;
    }
    if (status == XKB_COMPOSE_COMPOSED) {
        length = xkb_compose_state_get_utf8(composeState_, text.utf8.data(), text.utf8.size());
    } else {
        length = xkb_state_key_get_utf8(xkbState_, code, text.utf8.data(), text.utf8.size());
    }
    const auto first = static_cast<unsigned char>(text.utf8[0]);
    const bool printable = first >= 0x20 && first != 0x7F;
    if (length <= 0 || static_cast<std::size_t>(length) >= text.utf8.size() || !printable) {
        return std::nullopt;
    }
    return text;
}

void WaylandWindow::repeatKey() {
    if (repeatKey_ == 0) {
        return;
    }
    const std::uint64_t now = monotonicNanoseconds();
    if (now < repeatNextNs_) {
        return;
    }
    repeatNextNs_ = std::max(repeatNextNs_ + repeatIntervalNs_, now);
    pending_.push_back(
        WindowEvent{now, KeyRepeatEvent{keyCodeFromEvdev(repeatKey_), labelOf(repeatKey_)}});
    if (repeatText_) {
        pending_.push_back(WindowEvent{now, *repeatText_});
    }
}

void WaylandWindow::injectKeyForTest(std::uint32_t evdevKey, bool pressed) {
    emitKey(monotonicNanoseconds(), evdevKey, pressed);
}

void WaylandWindow::onPointerEnter(std::uint32_t serial, double x, double y) {
    pointerFocused_ = true;
    pointerSerial_ = serial;
    pointerX_ = x;
    pointerY_ = y;
    updateCursor();
    push(MouseMoveEvent{x * scale_, y * scale_});
}

void WaylandWindow::onPointerMotion(double x, double y) {
    const std::uint64_t timestamp = takeTimestamp(pendingPointerTimestamp_);
    if (pointerFocused_ && !pointerLocked_) {
        pointerX_ = x;
        pointerY_ = y;
        pushAt(timestamp, MouseMoveEvent{x * scale_, y * scale_});
    }
}

void WaylandWindow::onPointerButton(std::uint32_t button, bool pressed) {
    const std::uint64_t timestamp = takeTimestamp(pendingPointerTimestamp_);
    if (pointerFocused_) {
        const MouseButton which = mouseButtonFromLinux(button);
        const std::uint8_t clicks =
            pressed ? clicks_.press(which, timestamp, pointerX_, pointerY_, {}) : std::uint8_t{1};
        pushAt(timestamp, MouseButtonEvent{which, pressed, clicks});
    }
}

void WaylandWindow::onPointerAxis(bool vertical, double notches) {
    const std::uint64_t timestamp = takeTimestamp(pendingPointerTimestamp_);
    if (!pointerFocused_) {
        return;
    }
    if (scrollTimestamp_ == 0) {
        scrollTimestamp_ = timestamp;
    }
    (vertical ? scrollContinuousY_ : scrollContinuousX_) += notches;
}

void WaylandWindow::onPointerLeave() {
    pointerFocused_ = false;
    pointerSerial_ = 0; // cursor requests need the serial of the current enter
    scrollDiscreteX_ = scrollDiscreteY_ = scrollContinuousX_ = scrollContinuousY_ = 0.0;
    scrollTimestamp_ = 0;
}

void WaylandWindow::onScrollFrame() {
    const double dx = scrollDiscreteX_ != 0.0 ? scrollDiscreteX_ : scrollContinuousX_;
    const double dy = scrollDiscreteY_ != 0.0 ? scrollDiscreteY_ : scrollContinuousY_;
    if (dx != 0.0 || dy != 0.0) {
        // Wayland: positive vertical axis values scroll down (toward the user).
        pushAt(scrollTimestamp_ != 0 ? scrollTimestamp_ : monotonicNanoseconds(),
               ScrollEvent{dx, -dy});
    }
    scrollDiscreteX_ = scrollDiscreteY_ = scrollContinuousX_ = scrollContinuousY_ = 0.0;
    scrollTimestamp_ = 0;
}

void WaylandWindow::releaseKeyboard() {
    if (keyboard_ == nullptr) {
        return;
    }
    if (wl_keyboard_get_version(keyboard_) >= WL_KEYBOARD_RELEASE_SINCE_VERSION) {
        wl_keyboard_release(keyboard_);
    } else {
        wl_keyboard_destroy(keyboard_);
    }
    keyboard_ = nullptr;
    keyboardFocused_ = false;
    repeatKey_ = 0;
}

void WaylandWindow::releasePointer() {
    if (pointer_ == nullptr) {
        return;
    }
    if (wl_pointer_get_version(pointer_) >= WL_POINTER_RELEASE_SINCE_VERSION) {
        wl_pointer_release(pointer_);
    } else {
        wl_pointer_destroy(pointer_);
    }
    pointer_ = nullptr;
    pointerFocused_ = false;
    pointerSerial_ = 0;
}

void WaylandWindow::updateCursor() {
    if (pointer_ == nullptr || pointerSerial_ == 0) {
        return;
    }
    if (pointerLocked_) {
        wl_pointer_set_cursor(pointer_, pointerSerial_, nullptr, 0, 0);
    } else if (cursorShapeDevice_ != nullptr) {
        wp_cursor_shape_device_v1_set_shape(cursorShapeDevice_, pointerSerial_,
                                            protocolShape(cursorShape_));
    }
}

void WaylandWindow::setCursor(CursorShape shape) {
    if (shape != cursorShape_) {
        cursorShape_ = shape;
        updateCursor();
    }
}

Result<void> WaylandWindow::setPointerLocked(bool locked) {
    if (!locked) {
        releasePointerLock();
        return {};
    }
    if (lockedPointer_ != nullptr) {
        return {};
    }
    if (pointer_ == nullptr || pointerConstraints_ == nullptr ||
        relativePointerManager_ == nullptr) {
        return makeError(ErrorCode::Unsupported,
                         "pointer lock needs a pointer, pointer-constraints and relative-pointer");
    }
    static constexpr zwp_locked_pointer_v1_listener kLockListener{
        .locked =
            [](void* data, zwp_locked_pointer_v1*) {
                WaylandWindow* window = self(data);
                window->pointerLocked_ = true;
                window->updateCursor();
                window->push(PointerLockEvent{true});
            },
        .unlocked =
            [](void* data, zwp_locked_pointer_v1*) {
                WaylandWindow* window = self(data);
                window->pointerLocked_ = false;
                window->updateCursor();
                window->push(PointerLockEvent{false});
            },
    };
    static constexpr zwp_relative_pointer_v1_listener kRelativeListener{
        .relative_motion =
            [](void* data, zwp_relative_pointer_v1*, std::uint32_t, std::uint32_t, wl_fixed_t,
               wl_fixed_t, wl_fixed_t dxUnaccel, wl_fixed_t dyUnaccel) {
                WaylandWindow* window = self(data);
                if (window->pointerLocked_) {
                    window->push(MouseDeltaEvent{wl_fixed_to_double(dxUnaccel),
                                                 wl_fixed_to_double(dyUnaccel)});
                }
            },
    };
    lockedPointer_ =
        zwp_pointer_constraints_v1_lock_pointer(pointerConstraints_, surface_, pointer_, nullptr,
                                                ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    zwp_locked_pointer_v1_add_listener(lockedPointer_, &kLockListener, this);
    relativePointer_ =
        zwp_relative_pointer_manager_v1_get_relative_pointer(relativePointerManager_, pointer_);
    zwp_relative_pointer_v1_add_listener(relativePointer_, &kRelativeListener, this);
    // lock_pointer is not double-buffered; committing here would latch a pending configure ack,
    // viewport or buffer scale against a stale buffer. The renderer's next present commits.
    wl_display_flush(display_);
    return {};
}

void WaylandWindow::releasePointerLock() {
    destroyIf(relativePointer_, zwp_relative_pointer_v1_destroy);
    destroyIf(lockedPointer_, zwp_locked_pointer_v1_destroy);
    if (pointerLocked_) {
        pointerLocked_ = false;
        push(PointerLockEvent{false});
    }
    updateCursor();
}

void WaylandWindow::destroyInput() noexcept {
    destroyIf(relativePointer_, zwp_relative_pointer_v1_destroy);
    destroyIf(lockedPointer_, zwp_locked_pointer_v1_destroy);
    destroyIf(cursorShapeDevice_, wp_cursor_shape_device_v1_destroy);
    destroyIf(keyboardTimestamps_, zwp_input_timestamps_v1_destroy);
    destroyIf(pointerTimestamps_, zwp_input_timestamps_v1_destroy);
    releaseKeyboard();
    releasePointer();
    if (xkbState_ != nullptr) {
        xkb_state_unref(xkbState_);
        xkbState_ = nullptr;
    }
    if (keymap_ != nullptr) {
        xkb_keymap_unref(keymap_);
        keymap_ = nullptr;
    }
    if (composeState_ != nullptr) {
        xkb_compose_state_unref(composeState_);
        composeState_ = nullptr;
    }
    if (composeTable_ != nullptr) {
        xkb_compose_table_unref(composeTable_);
        composeTable_ = nullptr;
    }
    if (xkbContext_ != nullptr) {
        xkb_context_unref(xkbContext_);
        xkbContext_ = nullptr;
    }
}

} // namespace kagami::platform::detail
