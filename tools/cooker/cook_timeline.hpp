// SPDX-License-Identifier: Apache-2.0
#pragma once

// Sequence sources (`.sequence.json`, docs/gameplay.md §7.2).

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/runtime/timeline.hpp>

#include <vector>

struct yyjson_val; // NOLINT(readability-identifier-naming): yyjson's C type name.

namespace kagami::cooker {

[[nodiscard]] Result<runtime::Timeline> parseTimeline(const yyjson_val* json);
/// The sounds it plays, sorted, each once.
[[nodiscard]] std::vector<Guid> timelineDependencies(const runtime::Timeline& timeline);

} // namespace kagami::cooker
