// SPDX-License-Identifier: Apache-2.0
#pragma once

// Tiles of navigation meshes by content key, and the file `navmesh.bin` next to the manifest, in
// which the cooker leaves those of the scenes (docs/gameplay.md §9.1). They only save time: the
// world builds a tile that it does not find.

#include <kagami/core/error.hpp>
#include <kagami/core/hash.hpp>

#include <cstddef>
#include <map>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::runtime {

/// The key covers all that a tile depends on, and the version of the builder. A tile without
/// walkable ground is empty.
using NavTiles = std::map<Hash128, std::vector<std::byte>>;

inline constexpr std::string_view kNavTilesFile = "navmesh.bin";

[[nodiscard]] std::vector<std::byte> writeNavTiles(const NavTiles& tiles);
/// Fails when the bytes are not those of writeNavTiles().
[[nodiscard]] Result<NavTiles> readNavTiles(std::span<const std::byte> bytes);

} // namespace kagami::runtime
