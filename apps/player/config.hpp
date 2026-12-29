// SPDX-License-Identifier: Apache-2.0
#pragma once

// Game configuration helpers for the generic host (RFC 0006 §3.6, F9): builds a runtime ActionMap
// from a GameDescription and derives control-rebinding rows dynamically.

#include "package.hpp"

#include <kagami/core/error.hpp>
#include <kagami/runtime/actions.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace kagami::player {

/// One rebindable control row derived from an ActionMap (matching `key.<id>` / `pad.<id>` UI
/// conventions).
struct ControlSlot {
    std::string action;
    std::string keyUiId;
    std::string padUiId;
    runtime::ActionKind kind = runtime::ActionKind::Button;
    std::uint8_t part = 0;

    friend bool operator==(const ControlSlot&, const ControlSlot&) = default;
};

/// Converts `game.actions` into a validated runtime ActionMap using `runtime::parseBinding()`.
[[nodiscard]] Result<runtime::ActionMap> buildActionMap(const exporter::GameDescription& game);

/// Derives control-rebinding rows dynamically from `map`.
[[nodiscard]] std::vector<ControlSlot> deriveControls(const runtime::ActionMap& map);

} // namespace kagami::player
