// SPDX-License-Identifier: Apache-2.0
// Physical key tables. Linux evdev codes 1..88 are, by construction, the PC set-1 scancodes,
// so one table serves both; extended (0xE0-prefixed) set-1 codes are remapped to their evdev
// equivalents first. Values are from linux/input-event-codes.h, written out so this file also
// builds on Windows.

#include <kagami/platform/input.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace kagami::platform {

namespace {

using enum KeyCode;

constexpr std::size_t kEvdevTableSize = 128;

constexpr std::array<KeyCode, kEvdevTableSize> makeEvdevTable() {
    std::array<KeyCode, kEvdevTableSize> t{};
    t[1] = Escape;
    t[2] = Digit1;
    t[3] = Digit2;
    t[4] = Digit3;
    t[5] = Digit4;
    t[6] = Digit5;
    t[7] = Digit6;
    t[8] = Digit7;
    t[9] = Digit8;
    t[10] = Digit9;
    t[11] = Digit0;
    t[12] = Minus;
    t[13] = Equal;
    t[14] = Backspace;
    t[15] = Tab;
    t[16] = Q;
    t[17] = W;
    t[18] = E;
    t[19] = R;
    t[20] = T;
    t[21] = Y;
    t[22] = U;
    t[23] = I;
    t[24] = O;
    t[25] = P;
    t[26] = LeftBracket;
    t[27] = RightBracket;
    t[28] = Enter;
    t[29] = LeftControl;
    t[30] = A;
    t[31] = S;
    t[32] = D;
    t[33] = F;
    t[34] = G;
    t[35] = H;
    t[36] = J;
    t[37] = K;
    t[38] = L;
    t[39] = Semicolon;
    t[40] = Apostrophe;
    t[41] = Grave;
    t[42] = LeftShift;
    t[43] = Backslash;
    t[44] = Z;
    t[45] = X;
    t[46] = C;
    t[47] = V;
    t[48] = B;
    t[49] = N;
    t[50] = M;
    t[51] = Comma;
    t[52] = Period;
    t[53] = Slash;
    t[54] = RightShift;
    t[56] = LeftAlt;
    t[57] = Space;
    t[58] = CapsLock;
    t[59] = F1;
    t[60] = F2;
    t[61] = F3;
    t[62] = F4;
    t[63] = F5;
    t[64] = F6;
    t[65] = F7;
    t[66] = F8;
    t[67] = F9;
    t[68] = F10;
    t[87] = F11;
    t[88] = F12;
    t[96] = Enter; // KEY_KPENTER
    t[97] = RightControl;
    t[100] = RightAlt;
    t[102] = Home;
    t[103] = Up;
    t[104] = PageUp;
    t[105] = Left;
    t[106] = Right;
    t[107] = End;
    t[108] = Down;
    t[109] = PageDown;
    t[110] = Insert;
    t[111] = Delete;
    t[125] = LeftSuper;
    t[126] = RightSuper;
    return t;
}

constexpr auto kEvdevTable = makeEvdevTable();

/// Extended set-1 scancode (low byte after 0xE0) -> evdev code.
constexpr std::uint32_t extendedSet1ToEvdev(std::uint32_t low) noexcept {
    switch (low) {
    case 0x1C:
        return 96; // keypad Enter
    case 0x1D:
        return 97; // right Ctrl
    case 0x38:
        return 100; // right Alt
    case 0x47:
        return 102; // Home
    case 0x48:
        return 103; // Up
    case 0x49:
        return 104; // Page Up
    case 0x4B:
        return 105; // Left
    case 0x4D:
        return 106; // Right
    case 0x4F:
        return 107; // End
    case 0x50:
        return 108; // Down
    case 0x51:
        return 109; // Page Down
    case 0x52:
        return 110; // Insert
    case 0x53:
        return 111; // Delete
    case 0x5B:
        return 125; // left Windows
    case 0x5C:
        return 126; // right Windows
    default:
        return 0;
    }
}

} // namespace

KeyCode keyCodeFromEvdev(std::uint32_t code) noexcept {
    return code < kEvdevTable.size() ? kEvdevTable.at(code) : KeyCode::Unknown;
}

KeyCode keyCodeFromSet1Scancode(std::uint32_t scancode) noexcept {
    if ((scancode & 0xFF00U) == 0xE000U) {
        return keyCodeFromEvdev(extendedSet1ToEvdev(scancode & 0xFFU));
    }
    // Plain set-1 codes up to 0x58 (F12) coincide with evdev codes.
    return scancode <= 0x58U ? keyCodeFromEvdev(scancode) : KeyCode::Unknown;
}

KeyCode keyCodeFromLabel(char32_t character) noexcept {
    const auto from = [&](KeyCode first, char32_t start) {
        return static_cast<KeyCode>(std::to_underlying(first) + (character - start));
    };
    if (character >= U'a' && character <= U'z') {
        return from(KeyCode::A, U'a');
    }
    if (character >= U'A' && character <= U'Z') {
        return from(KeyCode::A, U'A');
    }
    if (character >= U'0' && character <= U'9') {
        return from(KeyCode::Digit0, U'0');
    }
    constexpr std::array kPunctuation{
        std::pair{U'-', Minus},        std::pair{U'=', Equal},      std::pair{U'[', LeftBracket},
        std::pair{U']', RightBracket}, std::pair{U'\\', Backslash}, std::pair{U';', Semicolon},
        std::pair{U'\'', Apostrophe},  std::pair{U'`', Grave},      std::pair{U',', Comma},
        std::pair{U'.', Period},       std::pair{U'/', Slash}};
    const auto* const found =
        std::ranges::find(kPunctuation, character, &std::pair<char32_t, KeyCode>::first);
    return found != kPunctuation.end() ? found->second : KeyCode::Unknown;
}

} // namespace kagami::platform
