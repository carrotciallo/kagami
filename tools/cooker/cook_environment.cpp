// SPDX-License-Identifier: Apache-2.0
#include "cook_environment.hpp"

#include "cook_texture.hpp"

#include <kagami/shader_lib/scene.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <vector>

namespace kagami::cooker {
namespace {

constexpr std::uint32_t kColumns = gpu::kEnvironmentTableWidth;
constexpr std::uint32_t kRows = gpu::kEnvironmentTableHeight;

constexpr float kMaxHalf = 65504.0F;

/// Texels [begin, end) that bilinear filtering can read inside cell `cell` of `cells`: the ones it
/// covers and one more on each side.
struct Footprint {
    std::int64_t begin = 0;
    std::int64_t end = 0;
};
[[nodiscard]] Footprint footprint(std::uint32_t cell, std::uint32_t cells, std::uint32_t texels) {
    return {
        .begin = static_cast<std::int64_t>(std::uint64_t{cell} * texels / cells) - 1,
        .end = static_cast<std::int64_t>(((std::uint64_t{cell + 1} * texels) + cells - 1) / cells) +
               1};
}

/// Mean luminance over the footprint of each cell times the cell's solid angle. The border texels
/// keep the weight of a cell above zero wherever the filtered image is.
[[nodiscard]] std::vector<float> cellWeights(const HdrPixels& pixels) {
    std::vector<float> luminance(std::size_t{pixels.width} * pixels.height);
    for (std::size_t i = 0; i < luminance.size(); ++i) {
        luminance[i] = (0.2126F * pixels.rgb[i * 3]) + (0.7152F * pixels.rgb[(i * 3) + 1]) +
                       (0.0722F * pixels.rgb[(i * 3) + 2]);
    }
    std::vector<float> weights;
    weights.reserve(std::size_t{kColumns} * kRows);
    constexpr double kRow = std::numbers::pi / kRows;
    constexpr double kColumn = 2.0 * std::numbers::pi / kColumns;
    const auto width = static_cast<std::int64_t>(pixels.width);
    const auto height = static_cast<std::int64_t>(pixels.height);
    for (std::uint32_t row = 0; row < kRows; ++row) {
        const Footprint ys = footprint(row, kRows, pixels.height);
        const double solidAngle = (std::cos(row * kRow) - std::cos((row + 1) * kRow)) * kColumn;
        for (std::uint32_t column = 0; column < kColumns; ++column) {
            const Footprint xs = footprint(column, kColumns, pixels.width);
            double sum = 0.0;
            for (std::int64_t y = ys.begin; y < ys.end; ++y) {
                const std::int64_t line = std::clamp<std::int64_t>(y, 0, height - 1) * width;
                for (std::int64_t x = xs.begin; x < xs.end; ++x) {
                    sum += luminance[static_cast<std::size_t>(line + ((x + width) % width))];
                }
            }
            const auto count = static_cast<double>((ys.end - ys.begin) * (xs.end - xs.begin));
            weights.push_back(static_cast<float>(sum / count * solidAngle));
        }
    }
    return weights;
}

} // namespace

Result<EnvironmentMap> cookEnvironment(std::span<const std::byte> encoded, JobSystem* jobs) {
    auto pixels = decodeHdr(encoded);
    if (!pixels) {
        return std::unexpected(pixels.error());
    }
    if (pixels->width != 2 * pixels->height) {
        return makeError(ErrorCode::InvalidArgument,
                         "an environment map needs an equirectangular image twice as wide as high");
    }
    // The peak becomes the largest half, where BC6H ends: the sun of an unclipped map is often
    // brighter, and the encoder is off by up to 9 % at the bright end of a block with a wide range
    // unless that end is the largest half.
    float peak = 0.0F;
    for (float& value : pixels->rgb) {
        value = std::isfinite(value) ? std::max(value, 0.0F) : 0.0F;
        peak = std::max(peak, value);
    }
    if (!(peak > 0.0F)) {
        return makeError(ErrorCode::InvalidArgument, "the environment map is black");
    }
    const float scale = peak / kMaxHalf;
    for (float& value : pixels->rgb) {
        value /= scale;
    }
    return EnvironmentMap{.image = encodeRgbFloat(pixels->width, pixels->height, pixels->rgb, jobs),
                          .environment = {.radianceScale = scale, .weights = cellWeights(*pixels)}};
}

} // namespace kagami::cooker
