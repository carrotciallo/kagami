// SPDX-License-Identifier: Apache-2.0
// UTF-16 <-> UTF-8 for the Win32 window and its text input.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

namespace kagami::platform::detail {

inline std::wstring widen(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int length =
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(),
                        length);
    return result;
}

inline std::string narrow(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    const auto count = static_cast<int>(text.size());
    const int bytes =
        WideCharToMultiByte(CP_UTF8, 0, text.data(), count, nullptr, 0, nullptr, nullptr);
    std::string utf8(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), count, utf8.data(), bytes, nullptr, nullptr);
    return utf8;
}

/// Turns a position in UTF-16 code units into one in UTF-8 bytes. Negative: no cursor (-1).
inline std::int32_t utf8Cursor(std::wstring_view text, LONG position) {
    if (position < 0) {
        return -1;
    }
    auto index = std::min(text.size(), static_cast<std::size_t>(position));
    if (index > 0 && index < text.size() && text[index] >= 0xDC00 && text[index] <= 0xDFFF) {
        --index; // Windows reports UTF-16 code units; do not split the surrogate pair.
    }
    return static_cast<std::int32_t>(narrow(text.substr(0, index)).size());
}

} // namespace kagami::platform::detail
