// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <charconv>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>

namespace kagami::app {

/// The whole of `text` as a number.
template <typename T>
[[nodiscard]] std::optional<T> parseNumber(std::string_view text) {
    T value{};
    const char* last = std::to_address(text.end());
    const auto [end, error] = std::from_chars(std::to_address(text.begin()), last, value);
    return error == std::errc{} && end == last ? std::optional(value) : std::nullopt;
}

} // namespace kagami::app
