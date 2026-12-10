// SPDX-License-Identifier: Apache-2.0
#pragma once

// AgX Base-style color-volume mapping, in linear Rec.2020 (D65).
// Construction: Eary Chow's prose explanation,
// https://github.com/godotengine/godot-proposals/issues/12317#issuecomment-2835824250 Numerical
// references (MIT): three.js r181, ShaderChunk/tonemapping_pars_fragment.glsl.js; Godot 4.4-stable,
// drivers/gles3/shaders/tonemap_inc.glsl (sigmoid fit and linearization). No Blender configuration,
// unlicensed generator, LUT, or matrix table is included.
//
// MIT reference attribution:
// Copyright (c) 2010-2025 three.js authors.
// Copyright (c) 2014-present Godot Engine contributors (see Godot AUTHORS.md).
// Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include <kagami/core/assert.hpp>
#include <kagami/core/color.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace kagami::color {
namespace detail {
struct AgxPrimaryParameters {
    double inset;
    double rotationRadians;
};

// Recovered analytically from the MIT three.js r181 reference in Rec.2020:
// XYZ' = rgbToXyz(Rec2020) * M; normalize each XYZ' column to xy, then compare its
// vector from D65 with the original primary: inset = 1-|v'|/|v|, angle = atan2(v×v',v·v').
// These named initial parameters are independently retunable in the M8 quality phase.
inline constexpr std::array<AgxPrimaryParameters, 3> kAgxInsetParameters{{
    {0.3599686546420652, 0.03734587719047821},
    {0.3062621705972440, -0.02143740357837141},
    {0.1983493794347757, -0.05326294245792944},
}};
// The outset has its own inset precursor, not the inverse of the input inset.
inline constexpr std::array<AgxPrimaryParameters, 3> kAgxOutsetParameters{{
    {0.3231743940483884, 0.0},
    {0.2832560582935639, 0.0},
    {0.03743261674651288, 0.0},
}};

[[nodiscard]] inline Mat3d
agxPrimaryMatrix(const std::array<AgxPrimaryParameters, 3>& parameters) noexcept {
    std::array<Chromaticity, 3> primaries{kRec2020.red, kRec2020.green, kRec2020.blue};
    for (std::size_t i = 0; i < primaries.size(); ++i) {
        auto& p = primaries.at(i);
        const auto& adjustment = parameters.at(i);
        const double x = p.x - kWhiteD65.x;
        const double y = p.y - kWhiteD65.y;
        const double sine = std::sin(adjustment.rotationRadians);
        const double cosine = std::cos(adjustment.rotationRadians);
        p = {kWhiteD65.x + ((1.0 - adjustment.inset) * ((cosine * x) - (sine * y))),
             kWhiteD65.y + ((1.0 - adjustment.inset) * ((sine * x) + (cosine * y)))};
    }
    // Map the adjusted primaries INTO the original frame: this adds channel crosstalk.
    return rgbToRgb({primaries.at(0), primaries.at(1), primaries.at(2), kWhiteD65}, kRec2020);
}

[[nodiscard]] constexpr double agxPolynomial(double x) noexcept {
    // Godot 4.4's monotone sixth-order fit, expressed in Horner form.
    return x * (0.021 +
                (x * (4.0111 + (x * (-25.682 + (x * (70.359 + (x * (-74.778 + (x * 27.069))))))))));
}
} // namespace detail

// C++23 does not require constexpr sin/cos: the two matrices are initialized once,
// never rebuilt by the per-color functions below.
inline const Mat3d kAgxInset = detail::agxPrimaryMatrix(detail::kAgxInsetParameters);
inline const Mat3d kAgxOutset = inverse(detail::agxPrimaryMatrix(detail::kAgxOutsetParameters));

inline constexpr double kAgxMiddleGray = 0.18;
/// Stops relative to 0.18 mid-grey, not absolute log2 bounds.
inline constexpr double kAgxMinStops = -10.0;
inline constexpr double kAgxMaxStops = 6.5;
/// log2(0.18) + [-10, +6.5].
inline constexpr double kAgxMinLog2 = -12.473931188332412;
inline constexpr double kAgxMaxLog2 = 4.026068811667588;

/// Scene-linear input -> normalized log2 exposure; black and negative values map to zero.
[[nodiscard]] inline double agxLogShaper(double linear) noexcept {
    constexpr double kBlack = kAgxMiddleGray / 1024.0;
    if (linear <= kBlack) {
        return 0.0;
    }
    return std::min((std::log2(linear) - kAgxMinLog2) / (kAgxMaxLog2 - kAgxMinLog2), 1.0);
}

/// Input is normalized exposure in [0,1]. Normalize the fit's 1.0001 endpoint to 1.
[[nodiscard]] constexpr double agxSigmoid(double normalizedExposure) noexcept {
    return detail::agxPolynomial(normalizedExposure) / detail::agxPolynomial(1.0);
}

namespace detail {
[[nodiscard]] inline double agxLinearChannel(double linear) noexcept {
    return std::pow(agxSigmoid(agxLogShaper(linear)), 2.4);
}

// The exponential shoulder is tangent to the SDR curve at mid-grey. Its asymptote is
// peak/203, while the toe and middle-grey luminance stay independent of display peak.
inline constexpr double kAgxMidExposure = -kAgxMinStops / (kAgxMaxStops - kAgxMinStops);
inline const double kAgxMidOutput = std::pow(agxSigmoid(kAgxMidExposure), 2.4);
inline const double kAgxMidSlope = [] noexcept {
    constexpr double kX = kAgxMidExposure;
    constexpr double kDerivative =
        0.021 +
        (kX * (8.0222 + (kX * (-77.046 + (kX * (281.436 + (kX * (-373.89 + (kX * 162.414)))))))));
    return 2.4 * std::pow(agxSigmoid(kX), 1.4) * kDerivative / detail::agxPolynomial(1.0) /
           ((kAgxMaxStops - kAgxMinStops) * std::numbers::ln2 * kAgxMiddleGray);
}();

[[nodiscard]] inline double agxHdrChannel(double linear, double peak) noexcept {
    if (linear <= kAgxMiddleGray) {
        return agxLinearChannel(linear);
    }
    const double headroom = peak - kAgxMidOutput;
    return kAgxMidOutput -
           (headroom * std::expm1(-kAgxMidSlope * (linear - kAgxMiddleGray) / headroom));
}

[[nodiscard]] constexpr Vec3d agxClip(Vec3d color, double peak) noexcept {
    return {std::clamp(color.x, 0.0, peak), std::clamp(color.y, 0.0, peak),
            std::clamp(color.z, 0.0, peak)};
}
} // namespace detail

/// SDR display-linear Rec.2020, normalized to its peak (no output transfer encoding).
[[nodiscard]] inline Vec3d agx(Vec3d sceneLinear) noexcept {
    const auto inset = kAgxInset * sceneLinear;
    const Vec3d mapped{detail::agxLinearChannel(inset.x), detail::agxLinearChannel(inset.y),
                       detail::agxLinearChannel(inset.z)};
    return detail::agxClip(kAgxOutset * mapped, 1.0);
}

/// HDR display-linear Rec.2020 in nits, with 203-nit paper white. peakNits is finite and >= 203.
/// This is Kagami's analytic HDR extension, not a reproduction of a vendor HDR LUT.
[[nodiscard]] inline Vec3d agxHdr(Vec3d sceneLinear, double peakNits) noexcept {
    KAGAMI_ASSERT(peakNits >= kPaperWhiteNits, "AgX HDR peak must cover paper white");
    const double peak = peakNits / kPaperWhiteNits;
    const auto inset = kAgxInset * sceneLinear;
    const Vec3d mapped{detail::agxHdrChannel(inset.x, peak), detail::agxHdrChannel(inset.y, peak),
                       detail::agxHdrChannel(inset.z, peak)};
    const auto output = detail::agxClip(kAgxOutset * mapped, peak);
    return {output.x * kPaperWhiteNits, output.y * kPaperWhiteNits, output.z * kPaperWhiteNits};
}
} // namespace kagami::color
