// SPDX-License-Identifier: Apache-2.0
#pragma once

// Schema structs <-> Luau tables for the script host (Charter §19.4). Scalars are numbers,
// vectors and quaternions are arrays of numbers ({x, y, z} / {x, y, z, w}), enums are their
// names and string64 fields are strings. Guid, matrix and address fields are not visible.

#include <kagami/core/reflection.hpp>

#include <cstddef>
#include <optional>
#include <span>
#include <string>

struct lua_State;

namespace kagami::runtime {

/// Pushes a table with the visible fields of `type` read from `bytes`.
void pushStruct(lua_State* state, const reflect::TypeInfo& type, std::span<const std::byte> bytes);

/// Overwrites the fields of `bytes` that the table at stack `index` names; on failure returns
/// the reason (`bytes` may then be partly written).
[[nodiscard]] std::optional<std::string> readStruct(lua_State* state, int index,
                                                    const reflect::TypeInfo& type,
                                                    std::span<std::byte> bytes);

} // namespace kagami::runtime
