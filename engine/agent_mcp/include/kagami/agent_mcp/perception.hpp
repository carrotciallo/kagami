// SPDX-License-Identifier: Apache-2.0
#pragma once

// Agent perception (Charter §21.1 "HDR blindness"): luminance telemetry and a false-color view
// of the pre-DRT scene radiance, paired with SDR captures so a vision model can tell clipped
// highlights from bright-but-valid surfaces.

#include <kagami/core/error.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::agent_mcp {

/// Exposure-relative luminance above which a pixel counts as over-driven: 5 stops above the
/// exposure's diffuse white (relative 1.0), ~7.5 stops above mid grey.
inline constexpr double kOverdrivenRelative = 32.0;

inline constexpr std::size_t kFalseColorBandCount = 8;

[[nodiscard]] double exposureOf(float ev100) noexcept;

struct LuminanceStats {
    double p50 = 0.0; ///< Scene luminance percentiles, cd/m² (linear Rec.2020 Y).
    double p95 = 0.0;
    double p99 = 0.0;
    double max = 0.0;         ///< Reported only; never drives exposure decisions.
    double p99Relative = 0.0; ///< p99 times the camera exposure 1 / (1.2 * 2^EV100).
    bool overdriven = false;  ///< p99Relative > kOverdrivenRelative.
    /// Pixels whose luminance is +Inf or NaN. They rank above every finite pixel, as false
    /// color shows them in the over-driven band.
    std::size_t nonFinite = 0;
    std::array<double, kFalseColorBandCount> bandFractions{}; ///< In falseColorBands() order.
};

/// `radiance` holds RGBA float pixels in linear Rec.2020 nits.
[[nodiscard]] LuminanceStats luminanceStats(std::span<const float> radiance, float ev100);

/// One false-color band: pixels whose exposure-relative luminance is below `upperRelative`.
struct FalseColorBand {
    double upperRelative;
    std::array<std::uint8_t, 3> color;
    std::string_view label;
};
[[nodiscard]] std::span<const FalseColorBand> falseColorBands() noexcept;

/// RGBA8 false-color image of the exposure-relative luminance.
[[nodiscard]] std::vector<std::uint8_t> falseColor(std::span<const float> radiance, float ev100);

/// RGBA8 rows (top first) to a PNG file image.
[[nodiscard]] Result<std::vector<std::byte>> encodePng(std::uint32_t width, std::uint32_t height,
                                                       std::span<const std::uint8_t> rgba);

[[nodiscard]] std::string base64(std::span<const std::byte> data);

} // namespace kagami::agent_mcp
