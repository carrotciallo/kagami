// SPDX-License-Identifier: Apache-2.0
#pragma once

// Mesh cooking (docs/data_model.md §4): vertex cache/fetch optimization, meshlets, the cluster
// LOD hierarchy (meshoptimizer clusterlod) and BLAS LOD index sets at 1/2 and 1/4 triangles.

#include <kagami/runtime/cooked_assets.hpp>

#include <cstdint>
#include <vector>

namespace kagami::cooker {

/// `indices` is a non-empty triangle list into `vertices`.
[[nodiscard]] runtime::CookedMesh cookMesh(std::vector<gpu::MeshVertex> vertices,
                                           std::vector<std::uint32_t> indices);

} // namespace kagami::cooker
