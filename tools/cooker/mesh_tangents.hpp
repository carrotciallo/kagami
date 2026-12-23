// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/shader_lib/scene.hpp>

#include <cstdint>
#include <vector>

namespace kagami::cooker {

/// Derives vertex tangents from the texture coordinates, with MikkTSpace's weights (corner angles)
/// and glTF's sign: the bitangent points to smaller v. A vertex between mirrored and unmirrored
/// texture coordinates is split. Vertices whose triangles have no texture area keep their tangent.
/// Returns the vertex that each appended one was split from.
std::vector<std::uint32_t> generateTangents(std::vector<gpu::MeshVertex>& vertices,
                                            std::vector<std::uint32_t>& indices);

} // namespace kagami::cooker
