// SPDX-License-Identifier: Apache-2.0
#pragma once

// Animation graph sources (`.animgraph.json`, docs/gameplay.md §6.2).

#include <kagami/core/error.hpp>
#include <kagami/runtime/motion_graph.hpp>

struct yyjson_val; // NOLINT(readability-identifier-naming): yyjson's C type name.

namespace kagami::cooker {

[[nodiscard]] Result<runtime::MotionGraph> parseMotionGraph(const yyjson_val* json);

} // namespace kagami::cooker
