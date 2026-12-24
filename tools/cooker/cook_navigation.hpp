// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "cooker.hpp"

#include <kagami/runtime/manifest.hpp>

namespace kagami::cooker {

/// Writes the navigation tiles of every scene of `manifest` with an active Navigation next to it
/// (docs/gameplay.md §9.1), and takes those that the file has already. Does nothing when there is a
/// file and no asset `changed`. Without the tiles a world only starts slower, so a scene that does
/// not open is a warning.
[[nodiscard]] Result<void> cookNavigation(const CookOptions& options,
                                          const runtime::Manifest& manifest, bool changed);

} // namespace kagami::cooker
