// SPDX-License-Identifier: Apache-2.0
#pragma once

// .ktsnc container for TSNC neural texture sets (BC1 latent pyramid + compact 16 -> 32 -> 32 -> 16
// FP16 MLP weights + optional target map layout). Both offline encoders (tools/tsnc) and the
// runtime share this format definition.

#include <kagami/core/error.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/shader_lib/passes.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace kagami::runtime {

inline constexpr std::uint32_t kTsncMagic = 0x434E5354U; // "TSNC" little-endian.
inline constexpr std::uint32_t kTsncVersion1 = 1U;       // Raw channels (no map table).
inline constexpr std::uint32_t kTsncVersion2 = 2U;       // Includes optional PBR map table.
inline constexpr std::uint32_t kTsncOutputDim = 16U;

/// Describes one RGBA8 texture unpacked on the GPU from a TSNC channel bundle.
struct TsncMapDesc {
    std::uint32_t channelOffset = 0; ///< First MLP output channel [0, 15].
    std::uint32_t channelCount = 3;  ///< Channels consumed [1, 4].
    bool srgb = false;               ///< True: Rgba8Srgb; false: Rgba8Unorm.
    bool reconstructNormalZ = false; ///< True: 2-ch XY normal Z-reconstruct / unit normal mipgen.
    bool linearToSrgb = false;       ///< True: apply sRGB OETF to MLP output before RGBA8 pack.
};

/// One hardware BC1_RGB_UNORM latent plane in the pyramid.
struct TsncLatentPlane {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    /// Tightly packed 4x4 BC1 blocks: (width / 4) * (height / 4) * 8 bytes.
    std::vector<std::byte> bc1Bytes;
};

/// Deserialized TSNC neural texture set.
struct TsncTextureSet {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t channelCount = 0;
    std::vector<TsncLatentPlane> latents;
    std::array<std::uint16_t, gpu::kTsncWeightCount> weightsFp16{};
    /// Optional target map descriptors (0..kTsncMaxMaps). Empty for v1 raw-channel bundles.
    std::vector<TsncMapDesc> maps;
};

/// Tightly packed byte size of one BC1_RGB_UNORM latent plane.
[[nodiscard]] constexpr std::size_t tsncPlaneBytes(std::uint32_t width,
                                                   std::uint32_t height) noexcept {
    return (std::size_t{width} / 4U) * (std::size_t{height} / 4U) * 8U;
}

/// Serializes `set` into .ktsnc binary format (v1 when maps is empty, v2 when maps is non-empty).
[[nodiscard]] Result<std::vector<std::byte>> writeTsnc(const TsncTextureSet& set);

/// Deserializes a .ktsnc binary stream (supports both v1 and v2).
[[nodiscard]] Result<TsncTextureSet> readTsnc(std::span<const std::byte> bytes);

/// Queues `set` for GPU decode + mip generation inside `renderer`, returning one ImageId per map.
/// Uses `set.maps` when non-empty; otherwise `overrideMaps` must be supplied.
[[nodiscard]] Result<std::vector<renderer::ImageId>>
uploadTsncTextureSet(renderer::Renderer& renderer, const TsncTextureSet& set,
                     std::span<const TsncMapDesc> overrideMaps = {}, std::string_view name = {});

} // namespace kagami::runtime
