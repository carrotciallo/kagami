// SPDX-License-Identifier: Apache-2.0
#pragma once

// Standalone material assets (`*.material.json`, RFC 0006 §2 F8): PBR parameters matching
// procMaterial() plus texture GUID references, alphaMode/alphaCutoff, doubleSided, and an
// optional toon block.

#include "cooker.hpp"
#include "output.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <vector>

struct yyjson_val; // NOLINT(readability-identifier-naming): yyjson's C type name.

namespace kagami::cooker {

/// Parses a `*.material.json` object into a standalone cooked material.
[[nodiscard]] Result<runtime::CookedMaterial> parseMaterialAsset(const yyjson_val* root);

/// All texture GUIDs referenced by `material` (and its optional toon block), sorted and unique.
[[nodiscard]] std::vector<Guid> materialDependencies(const runtime::CookedMaterial& material);

/// Cooks a `*.material.json` source into a `cooked::AssetType::Material` (.kmat) artifact.
[[nodiscard]] Result<void> cookMaterial(Output& out, const Source& source);

} // namespace kagami::cooker
