// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <string>
#include <variant>

namespace kagami::runtime {

enum class UiBindingSource : std::uint8_t {
    Ecs,
    Luau,
    App, ///< Values of the application (UiApp). The world has none of them.
};
using UiValue = std::variant<std::monostate, bool, float, std::string>;

} // namespace kagami::runtime
