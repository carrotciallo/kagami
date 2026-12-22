// SPDX-License-Identifier: Apache-2.0
#pragma once

// Cooked colliders (.kcol) and physics materials (.kphysmat) (docs/physics.md §3).

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/runtime/cooked.hpp>

#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::runtime {

struct CookedColliderFile {
    std::vector<Guid> materials;   ///< By material slot; null uses the surface of the body.
    std::vector<std::byte> stream; ///< physics::CookedCollider::stream.
};

/// Written with the physics::colliderFormat() of this build.
[[nodiscard]] std::vector<std::byte> writeCookedCollider(const CookedColliderFile& collider);
/// Rejects files of another physics::colliderFormat().
[[nodiscard]] Result<CookedColliderFile> readCookedCollider(std::span<const std::byte> bytes);

/// Checks the documented ranges, and that `surface` ends within its 64 bytes.
[[nodiscard]] Result<void> validatePhysicsMaterial(const cooked::PhysicsMaterial& material);
[[nodiscard]] std::vector<std::byte>
writeCookedPhysicsMaterial(const cooked::PhysicsMaterial& material);
[[nodiscard]] Result<cooked::PhysicsMaterial>
readCookedPhysicsMaterial(std::span<const std::byte> bytes);

} // namespace kagami::runtime
