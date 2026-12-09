// SPDX-License-Identifier: Apache-2.0
#pragma once

// Component validation shared by commands (the MCP boundary) and script writes.

#include <kagami/core/error.hpp>
#include <kagami/runtime/components.hpp>
#include <kagami/runtime/ecs.hpp>

namespace kagami::runtime {

/// A finite placement with positive scale; the rotation is renormalized.
[[nodiscard]] Result<Transform> validated(const Transform& transform);
[[nodiscard]] Result<void> validateLight(const Light& light);
/// At most one Sun light per world (docs/rendering.md §3.4): `light`, about to be written to
/// `self` (invalid for a new entity), may be a Sun only if no other entity holds one.
[[nodiscard]] Result<void> validateSun(const Registry& registry, Entity self, const Light& light);
[[nodiscard]] Result<void> validateSpin(const Spin& spin);

} // namespace kagami::runtime
