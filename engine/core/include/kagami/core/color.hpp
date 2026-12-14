// SPDX-License-Identifier: Apache-2.0
#pragma once

// Color-space and photometric conventions (Charter §4, §11).
//
// The working space is linear Rec.2020 (D65). sRGB/Rec.709 assets are converted by an explicit
// primary conversion; ACES 2.0 takes AP0 input, reached by a Bradford chromatic adaptation from
// D65 to the ACES white point. All matrices are derived at compile time from the published
// chromaticities, so there are no hand-typed coefficients to drift.

#include <kagami/core/math.hpp>

#include <cmath>

namespace kagami::color {

struct Chromaticity {
    double x = 0.0;
    double y = 0.0;
    bool operator==(const Chromaticity&) const = default;
};

struct RgbColorSpace {
    Chromaticity red;
    Chromaticity green;
    Chromaticity blue;
    Chromaticity white;
    bool operator==(const RgbColorSpace&) const = default;
};

inline constexpr Chromaticity kWhiteD65{0.3127, 0.3290};
/// ACES white point (SMPTE ST 2065-1), approximately D60.
inline constexpr Chromaticity kWhiteAces{0.32168, 0.33767};

/// ITU-R BT.709 / sRGB primaries.
inline constexpr RgbColorSpace kRec709{{0.640, 0.330}, {0.300, 0.600}, {0.150, 0.060}, kWhiteD65};
/// P3-D65 (Display P3) primaries: the limiting gamut of the ACES HDR presets.
inline constexpr RgbColorSpace kP3D65{{0.680, 0.320}, {0.265, 0.690}, {0.150, 0.060}, kWhiteD65};
/// ITU-R BT.2020 primaries (the engine working space).
inline constexpr RgbColorSpace kRec2020{{0.708, 0.292}, {0.170, 0.797}, {0.131, 0.046}, kWhiteD65};
/// ACES AP0 primaries (ACES2065-1).
inline constexpr RgbColorSpace kAcesAp0{
    {0.7347, 0.2653}, {0.0000, 1.0000}, {0.0001, -0.0770}, kWhiteAces};

[[nodiscard]] constexpr Vec3d xyToXyz(const Chromaticity& c) noexcept {
    return {c.x / c.y, 1.0, (1.0 - c.x - c.y) / c.y};
}

/// RGB -> CIE XYZ matrix for a color space (SMPTE RP 177).
[[nodiscard]] constexpr Mat3d rgbToXyz(const RgbColorSpace& space) noexcept {
    const Vec3d r = xyToXyz(space.red);
    const Vec3d g = xyToXyz(space.green);
    const Vec3d b = xyToXyz(space.blue);
    const Mat3d primaries{{{{r.x, g.x, b.x}, {r.y, g.y, b.y}, {r.z, g.z, b.z}}}};
    const Vec3d s = inverse(primaries) * xyToXyz(space.white);
    return Mat3d{{{{r.x * s.x, g.x * s.y, b.x * s.z},
                   {r.y * s.x, g.y * s.y, b.y * s.z},
                   {r.z * s.x, g.z * s.y, b.z * s.z}}}};
}

/// Bradford chromatic adaptation from white point `from` to `to`, in XYZ.
[[nodiscard]] constexpr Mat3d bradfordAdaptation(const Chromaticity& from,
                                                 const Chromaticity& to) noexcept {
    constexpr Mat3d kBradford{
        {{{0.8951, 0.2664, -0.1614}, {-0.7502, 1.7135, 0.0367}, {0.0389, -0.0685, 1.0296}}}};
    const Vec3d src = kBradford * xyToXyz(from);
    const Vec3d dst = kBradford * xyToXyz(to);
    const Mat3d scale{{{{dst.x / src.x, 0, 0}, {0, dst.y / src.y, 0}, {0, 0, dst.z / src.z}}}};
    return inverse(kBradford) * scale * kBradford;
}

/// Linear RGB conversion between two color spaces, Bradford-adapted if the whites differ.
[[nodiscard]] constexpr Mat3d rgbToRgb(const RgbColorSpace& from,
                                       const RgbColorSpace& to) noexcept {
    const bool sameWhite = from.white.x == to.white.x && from.white.y == to.white.y;
    const Mat3d toXyz = rgbToXyz(from);
    const Mat3d fromXyz = inverse(rgbToXyz(to));
    if (sameWhite) {
        return fromXyz * toXyz;
    }
    return fromXyz * bradfordAdaptation(from.white, to.white) * toXyz;
}

/// Linear Rec.709 -> linear Rec.2020 (sRGB asset ingestion).
inline constexpr Mat3d kRec709ToRec2020 = rgbToRgb(kRec709, kRec2020);
/// Linear Rec.2020 (D65) -> ACES AP0 (ACES 2.0 DRT input).
inline constexpr Mat3d kRec2020ToAp0 = rgbToRgb(kRec2020, kAcesAp0);
/// CIE XYZ -> linear Rec.2020, for spectral quantities integrated against the CIE observer
/// (thin-film iridescence, docs/rendering.md §3.1).
inline constexpr Mat3d kXyzToRec2020 = inverse(rgbToXyz(kRec2020));

// --- Photometry (Charter §4) -------------------------------------------------------------------

/// Reference SDR paper white in nits (ITU-R BT.2408).
inline constexpr double kPaperWhiteNits = 203.0;

/// Point light: luminous power (lm) -> luminous intensity (cd), isotropic emission.
[[nodiscard]] constexpr double pointLightCandelaFromLumens(double lumens) noexcept {
    return lumens / (4.0 * kPiD);
}

/// Spot light: full power is assigned to the outer cone of half-angle `outerConeAngle`
/// (radians); the inner cone only shapes falloff.
[[nodiscard]] inline double spotLightCandelaFromLumens(double lumens,
                                                       double outerConeAngle) noexcept {
    return lumens / (2.0 * kPiD * (1.0 - std::cos(outerConeAngle)));
}

/// glTF emissive -> luminance in nits: glTF values are interpreted as cd/m².
[[nodiscard]] constexpr double emissiveNits(double emissiveFactor,
                                            double emissiveStrength) noexcept {
    return emissiveFactor * emissiveStrength;
}

} // namespace kagami::color
