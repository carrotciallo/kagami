// SPDX-License-Identifier: Apache-2.0
#include "win32_clipboard.hpp"

#include <kagami/core/log.hpp>

#include <algorithm>
#include <cstddef>

namespace kagami::platform::detail {
namespace {

/// One program at a time can have the clipboard open.
class OpenedClipboard {
public:
    explicit OpenedClipboard(HWND owner) : open_(OpenClipboard(owner) != FALSE) {
        if (!open_) {
            logWarn("another program has the clipboard open");
        }
    }
    ~OpenedClipboard() {
        if (open_) {
            CloseClipboard();
        }
    }
    OpenedClipboard(const OpenedClipboard&) = delete;
    OpenedClipboard& operator=(const OpenedClipboard&) = delete;
    OpenedClipboard(OpenedClipboard&&) = delete;
    OpenedClipboard& operator=(OpenedClipboard&&) = delete;

    explicit operator bool() const { return open_; }

private:
    bool open_;
};

} // namespace

void writeClipboard(HWND owner, std::string_view text) {
    const OpenedClipboard clipboard(owner);
    if (!clipboard) {
        return;
    }
    const std::wstring wide = widen(text);
    const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, (wide.size() + 1) * sizeof(wchar_t));
    if (memory == nullptr) {
        return;
    }
    auto* units = static_cast<wchar_t*>(GlobalLock(memory));
    *std::ranges::copy(wide, units).out = L'\0';
    GlobalUnlock(memory);
    EmptyClipboard();
    if (SetClipboardData(CF_UNICODETEXT, memory) == nullptr) {
        GlobalFree(memory); // Else it belongs to the system now.
    }
}

std::optional<std::string> readClipboard(HWND owner) {
    if (IsClipboardFormatAvailable(CF_UNICODETEXT) == FALSE) {
        return std::nullopt;
    }
    const OpenedClipboard clipboard(owner);
    const HGLOBAL memory = clipboard ? GetClipboardData(CF_UNICODETEXT) : nullptr;
    const auto* units =
        memory != nullptr ? static_cast<const wchar_t*>(GlobalLock(memory)) : nullptr;
    if (units == nullptr) {
        return std::nullopt;
    }
    std::wstring_view wide(units, GlobalSize(memory) / sizeof(wchar_t));
    wide = wide.substr(0, wide.find(L'\0')); // Programs may allocate more than they fill.
    std::wstring lines;
    lines.reserve(wide.size());
    for (std::size_t at = 0; at < wide.size(); ++at) {
        if (!wide.substr(at).starts_with(L"\r\n")) {
            lines += wide[at];
        }
    }
    GlobalUnlock(memory);
    return narrow(lines);
}

} // namespace kagami::platform::detail
