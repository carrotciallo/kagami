// SPDX-License-Identifier: Apache-2.0
#pragma once

// Edits that make entities, for SceneDocument::apply() before anything else changes the world.

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/math.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/world.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace kagami::editor {

enum class NewEntity : std::uint8_t { Empty, Spot, Rect, Sun };

/// Lights shine down.
[[nodiscard]] runtime::EditScene createEntity(const runtime::Registry& scene, NewEntity kind,
                                              const Vec3d& position);
/// Copies in the same places, with names and keys of their own. They name the copies of what was
/// copied with them, and else the same entities as before.
[[nodiscard]] runtime::EditScene duplicateEntities(const runtime::Registry& scene,
                                                   std::span<const runtime::Entity> entities);
/// Gives a component to those of `entities` that lack it, with its defaults and, where it names
/// one, `asset`. A Persistent component gets a key that no other has.
[[nodiscard]] runtime::EditScene addComponent(const runtime::Registry& scene,
                                              std::span<const runtime::Entity> entities,
                                              std::uint32_t component, const Guid& asset = {});
/// The entities as a scene file, for the clipboard. What names an entity that is not among them
/// names none. Their places become those from `origin`.
[[nodiscard]] std::string copyEntities(const runtime::Registry& scene,
                                       std::span<const runtime::Entity> entities,
                                       const Vec3d& origin = {});
/// Adds the entities of a scene file, in the same places. Fails if `text` is something else.
[[nodiscard]] Result<runtime::EditScene> pasteEntities(const runtime::Registry& scene,
                                                       std::string_view text);

} // namespace kagami::editor
