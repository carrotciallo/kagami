// SPDX-License-Identifier: Apache-2.0
#pragma once

// Internal helpers shared between scene_json.cpp and scene_prefabs.cpp for parsing `"groups"` and
// `"prefabs"` and recursively expanding prefab instances with overrides (RFC 0006 §2 F6).

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <cstddef>
#include <string_view>
#include <vector>

namespace kagami::runtime {

inline constexpr std::size_t kMaxPrefabDepth = 8;

/// Parses `json` into a Registry while tracking active prefab GUIDs in `stack` for cycle and depth
/// checks. When `directIds` is non-null, fills it with the scene's own direct `"entities"` ids.
[[nodiscard]] Result<Registry> parseSceneWithStack(std::string_view json,
                                                   const PrefabResolver& resolver,
                                                   std::vector<Guid>& stack, SceneIds* directIds,
                                                   std::vector<ExpandedPrefab>* expanded);

/// Parses and validates optional `"groups"` and `"prefabs"` members on a scene JSON root object.
[[nodiscard]] Result<SceneSourceMetadata> parseSceneMetadataFromRoot(yyjson_val const* root);

/// Expands `prefabs` into `registry` using `resolver`, checking cycles and kMaxPrefabDepth, and
/// tells `expanded`, unless that is null, what each of them made.
[[nodiscard]] Result<void> expandPrefabs(Registry& registry,
                                         const std::vector<PrefabInstance>& prefabs,
                                         const PrefabResolver& resolver, std::vector<Guid>& stack,
                                         std::vector<ExpandedPrefab>* expanded);

} // namespace kagami::runtime
