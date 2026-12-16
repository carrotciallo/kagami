// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/runtime/assets.hpp>

#include <cstdint>

namespace kagami::cooker {

enum class TerrainShape : std::uint8_t { Rock, Column, Arch, Terrain };

/// Density is the subdivision depth for rocks and the number of grid cells per axis otherwise.
[[nodiscard]] runtime::MeshBuffers makeTerrainMesh(TerrainShape shape, std::uint32_t density,
                                                   std::uint32_t seed);

} // namespace kagami::cooker
