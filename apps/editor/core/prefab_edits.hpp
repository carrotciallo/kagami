// SPDX-License-Identifier: Apache-2.0
#pragma once

// Changes of the groups and prefab instances in the text of a source scene (RFC 0006 §4 ED4). What
// they do not touch keeps every byte. runtime::parseSceneMetadata() reads both.

#include <kagami/core/error.hpp>
#include <kagami/core/math.hpp>
#include <kagami/runtime/scene_io.hpp>

#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>

namespace kagami::editor {

/// Adds an empty group with the next free id.
[[nodiscard]] Result<std::string> addGroup(std::string_view scene, std::string_view name,
                                           std::uint64_t parent = 0);
[[nodiscard]] Result<std::string> renameGroup(std::string_view scene, std::uint64_t group,
                                              std::string_view name);
/// What it holds goes to its parent.
[[nodiscard]] Result<std::string> removeGroup(std::string_view scene, std::uint64_t group);
/// Puts an entity into a group only; 0 is none.
[[nodiscard]] Result<std::string> setEntityGroup(std::string_view scene, std::uint64_t entity,
                                                 std::uint64_t group);

/// Puts entities and prefab instances into a group; 0 is none.
[[nodiscard]] Result<std::string> moveToGroup(std::string_view scene, std::uint64_t group,
                                              std::span<const std::uint64_t> entities,
                                              std::span<const std::uint64_t> instances);

/// Adds an instance; an `id` of 0 becomes the next free one.
[[nodiscard]] Result<std::string> addPrefabInstance(std::string_view scene,
                                                    runtime::PrefabInstance instance);
[[nodiscard]] Result<std::string> removePrefabInstance(std::string_view scene,
                                                       std::uint64_t instance);
[[nodiscard]] Result<std::string> placePrefabInstance(std::string_view scene,
                                                      std::uint64_t instance, const Vec3d& position,
                                                      const Quat& rotation, const Vec3& scale);
[[nodiscard]] Result<std::string>
renamePrefabInstance(std::string_view scene, std::uint64_t instance, std::string_view name);
[[nodiscard]] Result<std::string> setPrefabGroup(std::string_view scene, std::uint64_t instance,
                                                 std::uint64_t group);

/// Sets a component override of a member: an object with the fields that differ, or null for a
/// component that the instance lacks.
[[nodiscard]] Result<std::string> setPrefabOverride(std::string_view scene, std::uint64_t instance,
                                                    std::uint64_t member,
                                                    std::string_view component,
                                                    std::string_view value);
/// Without `component`, all overrides of the member; without `member`, all of the instance.
[[nodiscard]] Result<std::string> revertPrefabOverride(std::string_view scene,
                                                       std::uint64_t instance,
                                                       std::uint64_t member = 0,
                                                       std::string_view component = {});

/// Writes the overrides of an instance into the scene of the prefab.
[[nodiscard]] Result<std::string>
applyPrefabOverridesToSource(std::string_view prefab,
                             const std::map<std::uint64_t, std::string>& overrides);

} // namespace kagami::editor
