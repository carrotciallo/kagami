// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>
#include <kagami/runtime/ecs.hpp>

#include <span>
#include <string>
#include <vector>

namespace kagami::cooker {

/// The assets that the components of a scene name, any referenced prefab scenes, and those of
/// `"preload"` in its meta (docs/gameplay.md §5), ascending and each once. `file` is for messages.
[[nodiscard]] Result<std::vector<Guid>> sceneDependencies(const runtime::Registry& scene,
                                                          yyjson_val const* meta,
                                                          const std::string& file,
                                                          std::span<const Guid> prefabs = {});

} // namespace kagami::cooker
