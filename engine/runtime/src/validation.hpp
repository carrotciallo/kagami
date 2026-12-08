// SPDX-License-Identifier: Apache-2.0
#pragma once

// Component validation shared by commands (the MCP boundary) and script writes.

#include <kagami/core/error.hpp>
#include <kagami/runtime/components.hpp>

namespace kagami::runtime {

/// A finite placement with positive scale; the rotation is renormalized.
[[nodiscard]] Result<Transform> validated(const Transform& transform);
[[nodiscard]] Result<void> validateLight(const Light& light);
[[nodiscard]] Result<void> validateSpin(const Spin& spin);

} // namespace kagami::runtime
