// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/runtime/ecs.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace kagami::editor {

/// Brings the other fields of a component in line with `field`, which was just set, where the
/// world would refuse them together: the inner cone makes way for the outer one, a light that is no
/// spot has no gobo. What it cannot decide stays, and the world says what is wrong.
void settleComponent(std::uint32_t component, std::span<std::byte> value, std::string_view field);
/// The same for a resource.
void settleResource(std::uint32_t resource, std::span<std::byte> value, std::string_view field);

} // namespace kagami::editor
