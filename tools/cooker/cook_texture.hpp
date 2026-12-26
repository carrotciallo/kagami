// SPDX-License-Identifier: Apache-2.0
#pragma once

// Texture cooking (docs/data_model.md §4): decode, full mip chain built in linear space, then
// BC7 (LDR) or BC6H (HDR) block encoding with CMP_Core into a KTX2 image.

#include <kagami/core/error.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/runtime/ktx2.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace kagami::cooker {

enum class TextureRole : std::uint8_t {
    Color, ///< sRGB-encoded LDR color (base color, emissive) -> BC7 sRGB.
    Data,  ///< Linear LDR data (normals, metal/rough) -> BC7 UNORM.
    Hdr,   ///< Linear float radiance (.hdr) -> BC6H.
};

/// Linear RGB radiance, rows from the top.
struct HdrPixels {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<float> rgb;
};
/// Decodes a Radiance .hdr.
[[nodiscard]] Result<HdrPixels> decodeHdr(std::span<const std::byte> encoded);

/// Decodes PNG/JPEG (LDR roles) or Radiance HDR (Hdr role) and encodes the mip chain.
/// `jobs` may be null (serial); output is identical either way.
[[nodiscard]] Result<runtime::Ktx2Image> cookTexture(std::span<const std::byte> encoded,
                                                     TextureRole role, JobSystem* jobs);

/// Encodes an RGBA8 top level (sRGB or linear per `role`, which must not be Hdr).
[[nodiscard]] runtime::Ktx2Image encodeRgba8(std::uint32_t width, std::uint32_t height,
                                             std::span<const std::uint8_t> rgba, TextureRole role,
                                             JobSystem* jobs);
/// IEEE 754 binary16, round to nearest even; NaN and negative values become 0, large ones clamp
/// to the largest finite half.
[[nodiscard]] std::uint16_t toHalf(float value);

/// Encodes a linear RGB float top level as BC6H (negative values clamp to 0).
[[nodiscard]] runtime::Ktx2Image encodeRgbFloat(std::uint32_t width, std::uint32_t height,
                                                std::span<const float> rgb, JobSystem* jobs);

} // namespace kagami::cooker
