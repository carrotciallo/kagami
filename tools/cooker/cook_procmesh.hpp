// SPDX-License-Identifier: Apache-2.0
#pragma once

// Procedural mesh recipes (`.procmesh.json`, docs/data_model.md §4): the shape and its single
// material.

#include <kagami/core/error.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/cooked.hpp>

struct yyjson_val; // NOLINT(readability-identifier-naming): yyjson's C type name.

namespace kagami::cooker {

/// The mesh of a recipe object: `shape` (room, box, sphere, plane or panel) and its parameters.
[[nodiscard]] Result<runtime::MeshBuffers> procMesh(const yyjson_val* recipe);

/// The recipe's `material` object (absent: the glTF defaults). Factors only, no textures; each
/// member is checked against its glTF range.
[[nodiscard]] Result<runtime::cooked::Material> procMaterial(const yyjson_val* material);

} // namespace kagami::cooker
