// SPDX-License-Identifier: Apache-2.0
#pragma once

// Font sets (`.fontset.json`): docs/gameplay.md §9.

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>
#include <kagami/runtime/ui_fonts.hpp>

#include <vector>

namespace kagami::cooker {

[[nodiscard]] Result<runtime::FontSet> parseFontSet(const yyjson_val* json);
/// The fonts of its faces, sorted, each once.
[[nodiscard]] std::vector<Guid> dependenciesOf(const runtime::FontSet& set);

} // namespace kagami::cooker
