// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "win32_text.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace kagami::platform::detail {

/// Replaces the clipboard with UTF-8 text.
void writeClipboard(HWND owner, std::string_view text);
/// The text of the clipboard with LF line ends; empty if it holds none or another program has it.
[[nodiscard]] std::optional<std::string> readClipboard(HWND owner);

} // namespace kagami::platform::detail
