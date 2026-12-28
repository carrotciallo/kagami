// SPDX-License-Identifier: Apache-2.0
#pragma once

// Raw, timestamped window and input events (Charter §18). `platform` reports physical keys and
// device deltas; mapping to actions happens in `runtime`.
//
// Timestamps are nanoseconds on the monotonic clock of platform/system.hpp, so they can be
// assigned to fixed simulation ticks.

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <variant>
#include <vector>

namespace kagami::platform {

/// Physical key position (US layout names), independent of the active keyboard layout.
enum class KeyCode : std::uint8_t {
    Unknown,
    A,
    B,
    C,
    D,
    E,
    F,
    G,
    H,
    I,
    J,
    K,
    L,
    M,
    N,
    O,
    P,
    Q,
    R,
    S,
    T,
    U,
    V,
    W,
    X,
    Y,
    Z,
    Digit0,
    Digit1,
    Digit2,
    Digit3,
    Digit4,
    Digit5,
    Digit6,
    Digit7,
    Digit8,
    Digit9,
    Escape,
    Enter,
    Tab,
    Space,
    Backspace,
    Insert,
    Delete,
    Home,
    End,
    PageUp,
    PageDown,
    Left,
    Right,
    Up,
    Down,
    Minus,
    Equal,
    LeftBracket,
    RightBracket,
    Backslash,
    Semicolon,
    Apostrophe,
    Grave,
    Comma,
    Period,
    Slash,
    CapsLock,
    LeftShift,
    RightShift,
    LeftControl,
    RightControl,
    LeftAlt,
    RightAlt,
    LeftSuper,
    RightSuper,
    F1,
    F2,
    F3,
    F4,
    F5,
    F6,
    F7,
    F8,
    F9,
    F10,
    F11,
    F12,
    Count,
};

enum class MouseButton : std::uint8_t { Left, Right, Middle, Back, Forward, Other };

struct CloseRequestedEvent {};

/// New framebuffer size in pixels and content scale (1.0 = 96 DPI-equivalent).
struct ResizeEvent {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    double scale = 1.0;
};

struct FocusEvent {
    bool focused = false;
};

struct KeyEvent {
    KeyCode key = KeyCode::Unknown;
    /// Platform scancode (evdev code on Linux, set-1 scancode with 0xE000 extension on Win32).
    std::uint32_t scancode = 0;
    bool pressed = false;
    /// The key as the user's layout labels it: Z for the key labelled Z, wherever it is. The same
    /// as `key` where the layout has no such label, as on a Cyrillic one.
    KeyCode label = KeyCode::Unknown;
};

/// A key that is held down acts once more, at the rate the user set up. For text and navigation:
/// a KeyEvent comes only when a key goes down or up. The TextEvent of the key repeats with it.
struct KeyRepeatEvent {
    KeyCode key = KeyCode::Unknown;
    KeyCode label = KeyCode::Unknown; ///< As in KeyEvent.
};

/// Text produced by the active layout and input method, UTF-8, at most 4 bytes per event.
struct TextEvent {
    std::array<char, 8> utf8{};
};

/// Text input changes use UTF-8 byte offsets. A preedit cursor of -1 is hidden.
struct Preedit {
    std::string utf8;
    std::int32_t cursorBegin = -1;
    std::int32_t cursorEnd = -1;
};

struct Commit {
    std::string utf8;
};

struct DeleteSurrounding {
    std::uint32_t beforeBytes = 0;
    std::uint32_t afterBytes = 0;
};

struct TextInputEvent {
    std::variant<Preedit, Commit, DeleteSurrounding> change;
};

/// The text of the clipboard, some time after Window::requestPaste(). Valid UTF-8; lines end in LF.
struct PasteEvent {
    std::string utf8;
};

/// Files and directories that the user has dragged from another program and let go over the window.
/// While they are dragged the pointer sends no other event.
struct FileDropEvent {
    std::vector<std::filesystem::path> paths; ///< At least one, all absolute.
    double x = 0.0;                           ///< Framebuffer pixels.
    double y = 0.0;
};

/// Absolute pointer position in framebuffer pixels.
struct MouseMoveEvent {
    double x = 0.0;
    double y = 0.0;
};

/// Unaccelerated relative motion, delivered while the pointer is locked.
struct MouseDeltaEvent {
    double dx = 0.0;
    double dy = 0.0;
};

struct MouseButtonEvent {
    MouseButton button = MouseButton::Left;
    bool pressed = false;
    /// Of a press: 2 for a double click, 3 for a triple click, and so on.
    std::uint8_t clicks = 1;
};

/// Scroll in wheel notches (positive y = away from the user).
struct ScrollEvent {
    double dx = 0.0;
    double dy = 0.0;
};

struct PointerLockEvent {
    bool locked = false;
};

/// The window's display color information has changed; query Window::displayColorInfo().
struct DisplayColorChanged {};

using WindowEventPayload =
    std::variant<CloseRequestedEvent, ResizeEvent, FocusEvent, KeyEvent, KeyRepeatEvent, TextEvent,
                 TextInputEvent, PasteEvent, FileDropEvent, MouseMoveEvent, MouseDeltaEvent,
                 MouseButtonEvent, ScrollEvent, PointerLockEvent, DisplayColorChanged>;

struct WindowEvent {
    std::uint64_t timestampNs = 0;
    WindowEventPayload payload;
};

/// Maps a Linux evdev key code (linux/input-event-codes.h) to a KeyCode.
[[nodiscard]] KeyCode keyCodeFromEvdev(std::uint32_t code) noexcept;

/// Maps a PC set-1 scancode (0xE0xx for extended keys) to a KeyCode.
[[nodiscard]] KeyCode keyCodeFromSet1Scancode(std::uint32_t scancode) noexcept;

/// The key that types `character` without Shift on a US keyboard; Unknown if there is none.
[[nodiscard]] KeyCode keyCodeFromLabel(char32_t character) noexcept;

} // namespace kagami::platform
