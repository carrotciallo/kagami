// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/error.hpp>

#include <cstdint>
#include <span>
#include <variant>
#include <vector>

namespace kagami::test::ldr_flip {

enum class Encoding : std::uint8_t { Srgb, Linear };

/// Tightly packed RGB, Rec.709 primaries, top-to-bottom rows; floats must be finite in [0, 1].
struct Image {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::variant<std::span<const std::uint8_t>, std::span<const float>> pixels;
    Encoding encoding = Encoding::Srgb;
};

struct Comparison {
    std::vector<float> error; // One LDR-FLIP value in [0, 1] per pixel, in image order.
    double mean = 0.0;
    float p95 = 0.0F; // Unweighted nearest-rank percentile: sorted[ceil(0.95 * count) - 1].
};

/// Original implementation of Andersson et al. (2020), equations 4–10, at 67 pixels/degree.
/// Replicate borders. Test-only; does not use the existing NVIDIA FLIP wrapper or dependency.
[[nodiscard]] Result<Comparison> compare(const Image& reference, const Image& candidate);

} // namespace kagami::test::ldr_flip
