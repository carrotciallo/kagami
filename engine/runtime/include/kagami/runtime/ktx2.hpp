// SPDX-License-Identifier: Apache-2.0
#pragma once

// KTX 2.0 container for cooked textures (docs/data_model.md §4): one 2D image, a full mip chain,
// BC7 or BC6H, no supercompression and no key/value data. The cooker writes it, the runtime
// reads it; both sides live here so the layout has one definition.

#include <kagami/core/error.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::runtime {

enum class TextureFormat : std::uint8_t {
    Bc7Unorm,   ///< Data textures (normals, metal/rough).
    Bc7Srgb,    ///< Color textures: sRGB transfer, Rec.709 primaries.
    Bc6hUfloat, ///< HDR color, linear.
};

struct Ktx2Image {
    TextureFormat format = TextureFormat::Bc7Unorm;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    /// Block data per mip level, largest first; each level covers ceil(w/4) * ceil(h/4) blocks.
    std::vector<std::vector<std::byte>> levels;
};

/// Bytes of one mip level: 16 bytes per 4x4 block.
[[nodiscard]] std::size_t ktx2LevelBytes(std::uint32_t width, std::uint32_t height,
                                         std::uint32_t level) noexcept;

[[nodiscard]] std::vector<std::byte> writeKtx2(const Ktx2Image& image);
/// Accepts only what writeKtx2 produces (formats above, 2D, no supercompression).
[[nodiscard]] Result<Ktx2Image> readKtx2(std::span<const std::byte> bytes);

/// Where each level lies in a KTX2 file, for reading levels on their own (texture streaming).
struct Ktx2Level {
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
};
struct Ktx2Layout {
    TextureFormat format = TextureFormat::Bc7Unorm;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<Ktx2Level> levels; ///< Largest first.
};
/// Header and level index bytes of the longest chain (16384 x 16384, 15 levels).
inline constexpr std::size_t kKtx2HeaderBytes = 80 + (15 * 24);
/// Parses the first bytes of a file of `fileSize` bytes, as readKtx2 does; every level must lie
/// inside the file.
[[nodiscard]] Result<Ktx2Layout> readKtx2Layout(std::span<const std::byte> header,
                                                std::uint64_t fileSize);

} // namespace kagami::runtime
