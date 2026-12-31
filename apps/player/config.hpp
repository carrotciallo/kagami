// SPDX-License-Identifier: Apache-2.0
#pragma once

// Game configuration helpers for the generic host (RFC 0006 §3.6, F9): builds a runtime ActionMap
// from a GameDescription and derives control-rebinding rows dynamically.

#include "package.hpp"

#include <kagami/core/error.hpp>
#include <kagami/runtime/actions.hpp>
#include <kagami/runtime/manifest.hpp>

#include <cstdint>
#include <optional>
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

/// Resolves a default or explicitly selected scene in the game and cooked manifest.
[[nodiscard]] Result<Guid> startScene(const exporter::GameDescription& game,
                                      const runtime::Manifest& manifest,
                                      const std::optional<std::string>& selected = {});

/// Derives control-rebinding rows dynamically from `map`.
[[nodiscard]] std::vector<ControlSlot> deriveControls(const runtime::ActionMap& map);

} // namespace kagami::player
