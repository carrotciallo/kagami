// SPDX-License-Identifier: Apache-2.0
#include <kagami/agent_mcp/perception.hpp>
#include <kagami/core/assert.hpp>
#include <kagami/core/color.hpp>

#include <stb_image_write.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace kagami::agent_mcp {
namespace {

constexpr auto kLuminance = color::rgbToXyz(color::kRec2020).m[1];

[[nodiscard]] double luminanceAt(std::span<const float> radiance, std::size_t pixel) {
    const std::size_t base = pixel * 4;
    return (kLuminance[0] * double{radiance[base]}) + (kLuminance[1] * double{radiance[base + 1]}) +
           (kLuminance[2] * double{radiance[base + 2]});
}

// Stops are relative to mid grey (0.18); the last band starts at kOverdrivenRelative.
constexpr std::array kBands{
    FalseColorBand{0.18 / 64.0, {16, 0, 96}, "below -6 stops"},
    FalseColorBand{0.18 / 8.0, {0, 64, 255}, "-6 to -3 stops"},
    FalseColorBand{0.18 / 2.0, {0, 192, 192}, "-3 to -1 stops"},
    FalseColorBand{0.18 * 2.0, {128, 128, 128}, "-1 to +1 stops (mid grey)"},
    FalseColorBand{1.0, {0, 192, 0}, "+1 stop to diffuse white"},
    FalseColorBand{4.0, {230, 230, 0}, "diffuse white to +2 stops over white"},
    FalseColorBand{kOverdrivenRelative, {255, 128, 0}, "+2 to +5 stops over white"},
    FalseColorBand{std::numeric_limits<double>::infinity(), {255, 0, 0}, "over-driven"},
};
static_assert(kBands.size() == kFalseColorBandCount);

[[nodiscard]] std::size_t bandIndex(double relative) noexcept {
    for (std::size_t i = 0; i < kBands.size() - 1; ++i) {
        if (relative < kBands[i].upperRelative) {
            return i;
        }
    }
    return kBands.size() - 1; // Also catches NaN and +Inf.
}

// NOLINTNEXTLINE(misc-const-correctness): signature fixed by stbi_write_func.
void appendBytes(void* context, void* data, int size) {
    auto* out = static_cast<std::vector<std::byte>*>(context);
    const auto bytes =
        std::as_bytes(std::span(static_cast<const char*>(data), static_cast<std::size_t>(size)));
    out->insert(out->end(), bytes.begin(), bytes.end());
}

} // namespace

double exposureOf(float ev100) noexcept {
    const double clamped = std::isfinite(ev100) ? std::clamp(double{ev100}, -30.0, 30.0) : 0.0;
    return 1.0 / (1.2 * std::exp2(clamped));
}

LuminanceStats luminanceStats(std::span<const float> radiance, float ev100) {
    KAGAMI_ASSERT(radiance.size() % 4 == 0 && !radiance.empty(), "RGBA radiance expected");
    std::vector<double> y(radiance.size() / 4);
    std::size_t nonFinite = 0;
    std::array<std::size_t, kFalseColorBandCount> counts{};
    const double exposure = exposureOf(ev100);
    for (std::size_t i = 0; i < y.size(); ++i) {
        const double lum = luminanceAt(radiance, i);
        ++counts[bandIndex(lum * exposure)];
        if (std::isfinite(lum) || lum < 0.0) {
            y[i] = std::max(lum, 0.0); // -Inf is black.
            continue;
        }
        y[i] = std::numeric_limits<double>::max(); // +Inf and NaN: brighter than anything.
        ++nonFinite;
    }
    const auto percentile = [&y](double p) {
        const auto rank = static_cast<std::size_t>(p * static_cast<double>(y.size() - 1));
        std::ranges::nth_element(y, y.begin() + static_cast<std::ptrdiff_t>(rank));
        return y[rank];
    };
    LuminanceStats stats{.p50 = percentile(0.50),
                         .p95 = percentile(0.95),
                         .p99 = percentile(0.99),
                         .max = std::ranges::max(y)};
    stats.p99Relative = std::min(stats.p99 * exposure, std::numeric_limits<double>::max());
    stats.overdriven = stats.p99Relative > kOverdrivenRelative;
    stats.nonFinite = nonFinite;
    for (std::size_t i = 0; i < counts.size(); ++i) {
        stats.bandFractions[i] = static_cast<double>(counts[i]) / static_cast<double>(y.size());
    }
    return stats;
}

std::span<const FalseColorBand> falseColorBands() noexcept {
    return kBands;
}

std::vector<std::uint8_t> falseColor(std::span<const float> radiance, float ev100) {
    const double exposure = exposureOf(ev100);
    const std::size_t pixels = radiance.size() / 4;
    std::vector<std::uint8_t> out(pixels * 4);
    for (std::size_t i = 0; i < pixels; ++i) {
        const double relative = luminanceAt(radiance, i) * exposure;
        const FalseColorBand& band = kBands[bandIndex(relative)];
        std::ranges::copy(band.color, out.begin() + static_cast<std::ptrdiff_t>(i * 4));
        out[(i * 4) + 3] = 255;
    }
    return out;
}

Result<std::vector<std::byte>> encodePng(std::uint32_t width, std::uint32_t height,
                                         std::span<const std::uint8_t> rgba) {
    KAGAMI_ASSERT(rgba.size() == std::size_t{width} * height * 4, "RGBA8 size mismatch");
    std::vector<std::byte> png;
    const int ok =
        stbi_write_png_to_func(appendBytes, &png, static_cast<int>(width), static_cast<int>(height),
                               4, rgba.data(), static_cast<int>(width * 4));
    if (ok == 0) {
        return makeError(ErrorCode::Internal, "PNG encoding failed");
    }
    return png;
}

std::string base64(std::span<const std::byte> data) {
    constexpr std::string_view kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    for (std::size_t i = 0; i < data.size(); i += 3) {
        const std::size_t n = std::min<std::size_t>(3, data.size() - i);
        std::uint32_t chunk = 0;
        for (std::size_t j = 0; j < 3; ++j) {
            chunk = (chunk << 8U) | (j < n ? std::to_integer<std::uint32_t>(data[i + j]) : 0U);
        }
        for (std::size_t j = 0; j < 4; ++j) {
            out.push_back(j <= n ? kAlphabet[(chunk >> (18U - (6U * j))) & 0x3FU] : '=');
        }
    }
    return out;
}

} // namespace kagami::agent_mcp
