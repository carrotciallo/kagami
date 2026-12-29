// SPDX-License-Identifier: Apache-2.0
#pragma once

// Toon material parameters (RFC 0003 §3.1, docs/data_model.md §4): the VRMC_materials_mtoon 1.0
// import and the "toon" overrides of a model meta.

#include <kagami/core/error.hpp>
#include <kagami/runtime/cooked.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct yyjson_val; // NOLINT(readability-identifier-naming): yyjson's C type name.

namespace kagami::cooker {

/// A glTF textureInfo inside an MToon extension.
struct MToonTexture {
    std::size_t index = 0; ///< Into the glTF textures.
    std::size_t texcoord = 0;
};

/// One VRMC_materials_mtoon extension mapped to the Generic model. Texture GUIDs stay null; the
/// importer resolves the textures named here. Matcap, outline and UV animation are not imported.
struct MToonImport {
    runtime::cooked::ToonMaterial toon;
    std::optional<MToonTexture> shadeMultiply;
    std::optional<MToonTexture> shadingShift;
    std::optional<MToonTexture> rimMultiply;
};

/// Parses the extension's JSON text; `material` is the cooked material index.
[[nodiscard]] Result<MToonImport> parseMToon(std::string_view json, std::uint32_t material);

/// Parses a standalone toon block (as in a `.material.json` or a single entry of a model meta's
/// `"toon"` object). `path` is used for error messages.
[[nodiscard]] Result<runtime::cooked::ToonMaterial> parseToonMaterial(const yyjson_val* value,
                                                                      const std::string& path);

/// Applies a model meta's "toon" object (glTF material name -> parameters) to `toon`, which stays
/// sorted by material. Members not given keep their imported or default value. `names` holds the
/// glTF name of each cooked material (empty when unnamed).
[[nodiscard]] Result<void> applyToonOverrides(const yyjson_val* overrides,
                                              std::span<const std::string> names,
                                              std::vector<runtime::cooked::ToonMaterial>& toon);

} // namespace kagami::cooker
