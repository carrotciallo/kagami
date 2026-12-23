// SPDX-License-Identifier: Apache-2.0
#pragma once

// Acoustic presets of materials (docs/audio.md §7) in model metas and procmesh recipes.

#include <kagami/core/error.hpp>
#include <kagami/runtime/cooked.hpp>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

struct yyjson_val; // NOLINT(readability-identifier-naming): yyjson's C type name.

namespace kagami::cooker {

/// The gpu::Acoustic called `name` in lower case, "auto" included.
[[nodiscard]] Result<std::uint32_t> acousticPreset(std::string_view name);

/// Applies a model meta's "acoustic": the preset of every material, or an object of glTF material
/// name -> preset. Null does nothing.
[[nodiscard]] Result<void> applyAcoustic(const yyjson_val* overrides,
                                         std::span<const std::string> names,
                                         std::span<runtime::cooked::Material> materials);

} // namespace kagami::cooker
