// SPDX-License-Identifier: Apache-2.0
#pragma once

// Components and resources between their bytes in a world and their text in a scene file.

#include "json_text.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/reflection.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

using Bytes = std::vector<std::byte>;

[[nodiscard]] inline std::span<const std::byte> bytesAt(const void* value,
                                                        const reflect::TypeInfo& type) {
    return {static_cast<const std::byte*>(value), type.size};
}

/// Sets the struct `type` in `parent`, one of its members per line at `indent`.
void setStruct(JsonList& parent, const reflect::TypeOps& type, std::span<const std::byte> value,
               const void* current, std::string_view indent, const runtime::SceneIds& ids);

/// The structs of an entity, or the resources, before and after. None: not there.
struct Step {
    std::optional<std::string> from;
    std::optional<std::string> to;
};

/// Adds what a step changes, unless it removes the entity `id`, to the edit. 0: the resources.
[[nodiscard]] Result<void> addDifferences(runtime::EditScene& edit, std::uint64_t id,
                                          const Step& step, const runtime::SceneIds& ids);

/// Adds what makes the components of `old` in `from` those of `now` in `to`. `names` has the
/// entities to name in place of others.
void addDifferences(runtime::EditScene& edit, const runtime::Registry& from, runtime::Entity old,
                    const runtime::Registry& to, runtime::Entity now,
                    const std::map<std::uint64_t, runtime::Entity>& names);
/// The edit that makes `after` of `before`. The entities that it creates are those that only
/// `after` has.
[[nodiscard]] runtime::EditScene differences(const runtime::Registry& before,
                                             const runtime::Registry& after);

/// Puts the components of other entities that name a removed one into the edit, naming none.
void forget(const runtime::Registry& world, runtime::EditScene& edit);

/// The fields of an override that brings a component of a prefab member from `current`, null
/// without one, to `value`. Overrides are in the space of the prefab.
[[nodiscard]] Result<std::string> overrideOf(const runtime::PrefabInstance& instance,
                                             const reflect::TypeOps& type,
                                             std::span<const std::byte> value, const void* current,
                                             const JsonItem* present,
                                             const runtime::SceneIds& members);

} // namespace kagami::editor
