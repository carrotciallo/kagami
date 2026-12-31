// SPDX-License-Identifier: Apache-2.0
#pragma once

// Mesh cooking (docs/data_model.md §4, docs/geometry.md §3): vertex cache/fetch optimization, the
// cluster LOD hierarchy (meshoptimizer clusterlod) as meshlets, BLAS LOD1-LOD3 index sets at 1/2,
// 1/4 and 1/8 triangles, and the coarse/fine page split.

#include <kagami/core/error.hpp>
#include <kagami/runtime/cooked_assets.hpp>

#include <cstdint>
#include <vector>

namespace kagami::cooker {

/// Split: coarse and fine page (streamable). Single: everything in the coarse page except the
/// LOD0 index list, for meshes that stay fully resident (emitters, docs/geometry.md §3.2).
enum class MeshPages : std::uint8_t { Split, Single };

/// Halves every edge longer than the limit until none is left (docs/geometry.md §3.1), for a mesh
/// in meters. The box of a large or long triangle that is not parallel to the axes is nearly empty,
/// and rays test it and its parents for nothing. An edge is halved for its length alone, so the
/// triangles on both sides of it agree, also across the seams and parts of a model.
void splitLongEdges(std::vector<gpu::MeshVertex>& vertices, std::vector<std::uint32_t>& indices);

/// `indices` is a non-empty triangle list into `vertices`. Fails when the cluster DAG is deeper
/// than cooked::kMaxClusterLevels or breaks error/bounds monotonicity.
[[nodiscard]] Result<runtime::CookedMesh> cookMesh(std::vector<gpu::MeshVertex> vertices,
                                                   std::vector<std::uint32_t> indices,
                                                   MeshPages pages);

/// A mesh that a skin deforms, with one influence per vertex: exact geometry in a single page, as
/// the errors of simplified geometry hold for the bind pose only (docs/animation.md §3).
[[nodiscard]] runtime::CookedMesh cookSkinnedMesh(std::vector<gpu::MeshVertex> vertices,
                                                  std::vector<gpu::SkinInfluence> influences,
                                                  std::vector<std::uint32_t> indices);

} // namespace kagami::cooker
