// SPDX-License-Identifier: Apache-2.0
#pragma once

// ECS entity handle and the component/resource id registry that generated schema headers
// specialize (docs/data_model.md §2).

#include <kagami/core/handle.hpp>

#include <cstdint>

namespace kagami::runtime {

struct EntityTag;
/// Generational entity handle: 32-bit index, 32-bit generation (0 = invalid).
using Entity = Handle<EntityTag>;

[[nodiscard]] constexpr Entity entityFromPacked(std::uint64_t packed) noexcept {
    return Entity::fromParts(static_cast<std::uint32_t>(packed),
                             static_cast<std::uint32_t>(packed >> 32U));
}

inline constexpr std::uint32_t kNoTypeId = UINT32_MAX;
/// Schema-order ids, specialized in kagami/runtime/components.hpp.
template <typename T>
inline constexpr std::uint32_t kComponentId = kNoTypeId;
template <typename T>
inline constexpr std::uint32_t kResourceId = kNoTypeId;

} // namespace kagami::runtime
