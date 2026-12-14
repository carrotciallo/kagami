// SPDX-License-Identifier: Apache-2.0
// ACES 2.0 Output Transform parameters, ported from the ASWF aces-core reference
// (github.com/aces-aswf/aces-core, commit 069b0bc3, lib/Lib.Academy.OutputTransform.ctl and
// lib/Lib.Academy.Tonescale.ctl; Apache-2.0, Copyright Contributors to the ACES Project).
// The structure and constants follow init_ODTParams; arithmetic is done in double. Matrices use
// the reference's row-vector convention (v' = v * M) and are stored that way for the shader.

#include "aces.hpp"

#include <kagami/core/agx.hpp>
#include <kagami/core/color.hpp>
#include <kagami/core/math.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace kagami::renderer::detail {
namespace {

using V3 = std::array<double, 3>;
using M3 = std::array<std::array<double, 3>, 3>;

constexpr int kTableSize = 360;
constexpr int kTotalTableSize = kTableSize + 2;
constexpr int kBaseIndex = 1;
constexpr double kHueLimit = 360.0;
constexpr int kCornerCount = 6;
constexpr int kTotalCornerCount = kCornerCount + 2;
constexpr int kMaxSortedCorners = 2 * kCornerCount;
constexpr double kReachCuspTolerance = 1e-3;
constexpr double kDisplayCuspTolerance = 1e-7;
constexpr double kGammaMinimum = 0.0;
constexpr double kGammaMaximum = 5.0;
constexpr double kGammaSearchStep = 0.4;
constexpr double kGammaAccuracy = 1e-5;

constexpr double kRefLuminance = 100.0;
constexpr double kLA = 100.0;
constexpr double kYb = 20.0;
constexpr std::array<double, 3> kSurround{0.9, 0.59, 0.9};
constexpr double kJScale = 100.0;
constexpr double kCamNlOffset = 0.2713 * 100.0;
constexpr double kCamNlScale = 4.0 * 100.0;

constexpr double kChromaCompress = 2.4;
constexpr double kChromaCompressFact = 3.3;
constexpr double kChromaExpand = 1.3;
constexpr double kChromaExpandFact = 0.69;
constexpr double kChromaExpandThr = 0.5;
constexpr double kSmoothCusps = 0.12;
constexpr double kSmoothM = 0.27;
constexpr double kCuspMidBlend = 1.3;
constexpr double kFocusGainBlend = 0.3;
constexpr double kFocusDistance = 1.35;
constexpr double kFocusDistanceScaling = 1.75;

constexpr color::RgbColorSpace kAp1{
    {0.713, 0.293}, {0.165, 0.830}, {0.128, 0.044}, color::kWhiteAces};
constexpr color::RgbColorSpace kCam16{
    {0.8336, 0.1735}, {2.3854, -1.4659}, {0.087, -0.125}, {0.333, 0.333}};

double modelGamma() {
    return kSurround[1] * (1.48 + std::sqrt(kYb / kRefLuminance));
}

// --- Row-vector matrix helpers (CTL mult_f3_f33 / mult_f33_f33) --------------------------------

V3 mul(const V3& v, const M3& m) {
    return {(v[0] * m[0][0]) + (v[1] * m[1][0]) + (v[2] * m[2][0]),
            (v[0] * m[0][1]) + (v[1] * m[1][1]) + (v[2] * m[2][1]),
            (v[0] * m[0][2]) + (v[1] * m[1][2]) + (v[2] * m[2][2])};
}

M3 mul(const M3& a, const M3& b) {
    M3 r{};
    for (std::size_t i = 0; i < 3; ++i) {
        for (std::size_t j = 0; j < 3; ++j) {
            r[i][j] = (a[i][0] * b[0][j]) + (a[i][1] * b[1][j]) + (a[i][2] * b[2][j]);
        }
    }
    return r;
}

M3 scaled(const M3& m, double s) {
    M3 r = m;
    for (auto& row : r) {
        for (double& value : row) {
            value *= s;
        }
    }
    return r;
}

M3 invert(const M3& m) {
    return kagami::inverse(Mat3d{m}).m;
}

M3 transpose(const Mat3d& m) {
    M3 r{};
    for (std::size_t i = 0; i < 3; ++i) {
        for (std::size_t j = 0; j < 3; ++j) {
            r[i][j] = m.m[j][i];
        }
    }
    return r;
}

/// CTL RGBtoXYZ_f33(C, 1.0): the transpose of the column-vector matrix in core.
M3 rgbToXyzRows(const color::RgbColorSpace& space) {
    return transpose(color::rgbToXyz(space));
}

M3 xyzToRgb(const color::RgbColorSpace& space) {
    return invert(rgbToXyzRows(space));
}

double wrapTo360(double hue) {
    const double y = std::fmod(hue, 360.0);
    return y < 0.0 ? y + 360.0 : y;
}

int huePositionInUniformTable(double hue, int tableSize) {
    return static_cast<int>(wrapTo360(hue) / kHueLimit * tableSize);
}

double baseHueForPosition(int index, int tableSize) {
    return index * kHueLimit / tableSize;
}

double lerp(double a, double b, double t) {
    return a + (t * (b - a));
}

// --- CAM (JMh) ---------------------------------------------------------------------------------

struct JMhParams {
    M3 rgbToCam16c{};
    M3 cam16cToRgb{};
    M3 coneToAab{};
    M3 aabToCone{};
    double fLn = 0.0;
    double cz = 0.0;
    double invCz = 0.0;
    double aWJ = 0.0;
    double invAWJ = 0.0;
};

double compressFwd(double rc) {
    const double f = std::pow(rc, 0.42);
    return f / (kCamNlOffset + f);
}

double compressInv(double ra) {
    const double limited = std::min(ra, 0.99);
    return std::pow((kCamNlOffset * limited) / (1.0 - limited), 1.0 / 0.42);
}

double signedCompressFwd(double v) {
    return std::copysign(compressFwd(std::fabs(v)), v);
}

double signedCompressInv(double v) {
    return std::copysign(compressInv(std::fabs(v)), v);
}

double achromaticToJ(double a, double cz) {
    return kJScale * std::pow(a, cz);
}

double jToAchromatic(double j, double invCz) {
    return std::pow(j * (1.0 / kJScale), invCz);
}

double yToJ(double y, const JMhParams& p) {
    const double ra = compressFwd(std::fabs(y) * p.fLn);
    return std::copysign(achromaticToJ(ra * p.invAWJ, p.cz), y);
}

V3 rgbToAab(const V3& rgb, const JMhParams& p) {
    const V3 m = mul(rgb, p.rgbToCam16c);
    return mul(V3{signedCompressFwd(m[0]), signedCompressFwd(m[1]), signedCompressFwd(m[2])},
               p.coneToAab);
}

V3 rgbToJMh(const V3& rgb, const JMhParams& p) {
    const V3 aab = rgbToAab(rgb, p);
    if (aab[0] <= 0.0) {
        return {0.0, 0.0, 0.0};
    }
    const double hue = wrapTo360(std::atan2(aab[2], aab[1]) * 180.0 / kPiD);
    return {achromaticToJ(aab[0], p.cz), std::sqrt((aab[1] * aab[1]) + (aab[2] * aab[2])), hue};
}

V3 jmhToRgb(const V3& jmh, const JMhParams& p) {
    const double h = jmh[2] * kPiD / 180.0;
    const V3 aab{jToAchromatic(jmh[0], p.invCz), jmh[1] * std::cos(h), jmh[1] * std::sin(h)};
    const V3 a = mul(aab, p.aabToCone);
    return mul(V3{signedCompressInv(a[0]), signedCompressInv(a[1]), signedCompressInv(a[2])},
               p.cam16cToRgb);
}

JMhParams makeJMhParams(const color::RgbColorSpace& primaries) {
    const M3 matrix16 = xyzToRgb(kCam16);
    const M3 baseConeToAab{{{2.0, 1.0, 1.0 / 9.0},
                            {1.0, -12.0 / 11.0, 1.0 / 9.0},
                            {1.0 / 20.0, 1.0 / 11.0, -2.0 / 9.0}}};
    const M3 toXyz = rgbToXyzRows(primaries);
    const V3 xyzW = mul(V3{kRefLuminance, kRefLuminance, kRefLuminance}, toXyz);
    const double yW = xyzW[1];
    const V3 rgbW = mul(xyzW, matrix16);
    const double k = 1.0 / ((5.0 * kLA) + 1.0);
    const double k4 = k * k * k * k;
    const double fL =
        (0.2 * k4 * (5.0 * kLA)) + (0.1 * std::pow(1.0 - k4, 2.0) * std::pow(5.0 * kLA, 1.0 / 3.0));
    const double fLn = fL / kRefLuminance;
    const V3 d{fLn * yW / rgbW[0], fLn * yW / rgbW[1], fLn * yW / rgbW[2]};
    const V3 rgbAw{signedCompressFwd(d[0] * rgbW[0]), signedCompressFwd(d[1] * rgbW[1]),
                   signedCompressFwd(d[2] * rgbW[2])};
    const M3 coneToAab = scaled(baseConeToAab, kCamNlScale);
    const double aW =
        (coneToAab[0][0] * rgbAw[0]) + (coneToAab[1][0] * rgbAw[1]) + (coneToAab[2][0] * rgbAw[2]);
    const M3 rgbToCam16 = scaled(mul(toXyz, matrix16), kRefLuminance);
    const M3 diag{{{d[0], 0.0, 0.0}, {0.0, d[1], 0.0}, {0.0, 0.0, d[2]}}};

    JMhParams p;
    p.rgbToCam16c = mul(rgbToCam16, diag);
    p.cam16cToRgb = invert(p.rgbToCam16c);
    for (std::size_t i = 0; i < 3; ++i) {
        p.coneToAab[i] = {coneToAab[i][0] / aW, coneToAab[i][1] * 43.0 * kSurround[2],
                          coneToAab[i][2] * 43.0 * kSurround[2]};
    }
    p.aabToCone = invert(p.coneToAab);
    p.fLn = fLn;
    p.cz = modelGamma();
    p.invCz = 1.0 / p.cz;
    p.aWJ = compressFwd(fL);
    p.invAWJ = 1.0 / p.aWJ;
    return p;
}

// --- Tonescale (Lib.Academy.Tonescale.ctl) -----------------------------------------------------

struct TsParams {
    double nR = 100.0;
    double g = 1.15;
    double t1 = 0.04;
    double cT = 0.0;
    double s2 = 0.0;
    double m2 = 0.0;
    double forwardLimit = 0.0;
    double logPeak = 0.0;
};

TsParams makeTsParams(double peak) {
    const double nR = 100.0;
    const double g = 1.15;
    const double c = 0.18;
    const double cD = 10.013;
    const double wG = 0.14;
    const double t1 = 0.04;
    const double rHit =
        128.0 + ((896.0 - 128.0) * (std::log(peak / nR) / std::log(10000.0 / 100.0)));
    const double m0 = peak / nR;
    const double m1 = 0.5 * (m0 + std::sqrt(m0 * (m0 + (4.0 * t1))));
    const double wI = std::log2(peak / 100.0);
    const double cT = cD / nR * (1.0 + (wI * wG));
    const double gIp = 0.5 * (cT + std::sqrt(cT * (cT + (4.0 * t1))));
    const double ratio =
        std::pow(gIp / (m1 / std::pow((rHit / m1) / ((rHit / m1) + 1.0), g)), 1.0 / g);
    const double gIpp2 = -(m1 * ratio) / (ratio - 1.0);
    const double w2 = c / gIpp2;
    const double s2 = w2 * m1;
    const double u2 = std::pow((rHit / m1) / ((rHit / m1) + w2), g);
    return TsParams{.nR = nR,
                    .g = g,
                    .t1 = t1,
                    .cT = cT,
                    .s2 = s2,
                    .m2 = m1 / u2,
                    .forwardLimit = 8.0 * rHit,
                    .logPeak = std::log10(peak / nR)};
}

// --- Gamut compression helpers used while fitting the tables -----------------------------------

struct Odt {
    double peak = 0.0;
    JMhParams input;
    JMhParams reach;
    JMhParams limit;
    TsParams ts;
    double limitJMax = 0.0;
    double modelGammaInv = 0.0;
    double midJ = 0.0;
    double focusDist = 0.0;
    double lowerHullGammaInv = 0.0;
};

double computeFocusJ(double cuspJ, double midJ, double limitJMax) {
    return lerp(cuspJ, midJ, std::min(1.0, kCuspMidBlend - (cuspJ / limitJMax)));
}

double focusGain(double j, double threshold, double limitJMax, double focusDist) {
    double gain = limitJMax * focusDist;
    if (j > threshold) {
        double adjustment = std::log10((limitJMax - threshold) / std::max(0.0001, limitJMax - j));
        adjustment = (adjustment * adjustment) + 1.0;
        gain *= adjustment;
    }
    return gain;
}

double solveJIntersect(double j, double m, double focusJ, double maxJ, double slopeGain) {
    const double mScaled = m / slopeGain;
    const double a = mScaled / focusJ;
    if (j < focusJ) {
        const double b = 1.0 - mScaled;
        const double c = -j;
        return -2.0 * c / (b + std::sqrt((b * b) - (4.0 * a * c)));
    }
    const double b = -(1.0 + mScaled + (maxJ * a));
    const double c = (maxJ * mScaled) + j;
    return -2.0 * c / (b - std::sqrt((b * b) - (4.0 * a * c)));
}

double compressionSlope(double intersectJ, double focusJ, double limitJMax, double slopeGain) {
    const double direction = intersectJ < focusJ ? intersectJ : limitJMax - intersectJ;
    return direction * (intersectJ - focusJ) / (focusJ * slopeGain);
}

double sminScaled(double a, double b, double reference) {
    const double s = kSmoothCusps * reference;
    const double h = std::max(s - std::fabs(a - b), 0.0) / s;
    return std::min(a, b) - (h * h * h * s * (1.0 / 6.0));
}

double lineBoundaryM(double jAxis, double slope, double invGamma, double jMax, double mMax,
                     double jReference) {
    const double shifted = jReference * std::pow(jAxis / jReference, invGamma);
    return shifted * mMax / (jMax - (slope * mMax));
}

double gamutBoundaryM(double cuspJ, double cuspM, double jMax, double gammaTopInv,
                      double gammaBottomInv, double jSource, double slope, double jCusp) {
    const double lower = lineBoundaryM(jSource, slope, gammaBottomInv, cuspJ, cuspM, jCusp);
    const double upper =
        lineBoundaryM(jMax - jSource, -slope, gammaTopInv, jMax - cuspJ, cuspM, jMax - jCusp);
    return sminScaled(lower, upper, cuspM);
}

// --- Tables -------------------------------------------------------------------------------------

V3 cubeCorner(int corner) {
    return {((corner + 1) % kCornerCount) < 3 ? 1.0 : 0.0,
            ((corner + 5) % kCornerCount) < 3 ? 1.0 : 0.0,
            ((corner + 3) % kCornerCount) < 3 ? 1.0 : 0.0};
}

using CornerTable = std::array<V3, kTotalCornerCount>;

/// Rotates six corners so the smallest hue comes first and pads both ends (CTL tables).
void rotateCorners(const std::array<V3, kCornerCount>& rgb, const std::array<V3, kCornerCount>& jmh,
                   CornerTable& rgbOut, CornerTable& jmhOut) {
    int minIndex = 0;
    for (int i = 0; i < kCornerCount; ++i) {
        if (jmh[static_cast<std::size_t>(i)][2] < jmh[static_cast<std::size_t>(minIndex)][2]) {
            minIndex = i;
        }
    }
    for (int i = 0; i < kCornerCount; ++i) {
        const auto from = static_cast<std::size_t>((i + minIndex) % kCornerCount);
        rgbOut[static_cast<std::size_t>(i) + 1] = rgb[from];
        jmhOut[static_cast<std::size_t>(i) + 1] = jmh[from];
    }
    rgbOut[0] = rgbOut[kCornerCount];
    rgbOut[kCornerCount + 1] = rgbOut[1];
    jmhOut[0] = jmhOut[kCornerCount];
    jmhOut[kCornerCount + 1] = jmhOut[1];
    jmhOut[0][2] -= kHueLimit;
    jmhOut[kCornerCount + 1][2] += kHueLimit;
}

CornerTable reachCorners(const Odt& p) {
    std::array<V3, kCornerCount> rgb{};
    std::array<V3, kCornerCount> jmh{};
    const double limitA = jToAchromatic(p.limitJMax, p.reach.invCz);
    for (std::size_t i = 0; i < kCornerCount; ++i) {
        const V3 corner = cubeCorner(static_cast<int>(i));
        double lower = 0.0;
        double upper = p.ts.forwardLimit;
        while ((upper - lower) > kReachCuspTolerance) {
            const double test = (lower + upper) / 2.0;
            const V3 sample{test * corner[0], test * corner[1], test * corner[2]};
            if (rgbToAab(sample, p.reach)[0] < limitA) {
                lower = test;
            } else {
                upper = test;
            }
        }
        rgb[i] = {upper * corner[0], upper * corner[1], upper * corner[2]};
        jmh[i] = rgbToJMh(rgb[i], p.reach);
    }
    CornerTable rgbOut{};
    CornerTable jmhOut{};
    rotateCorners(rgb, jmh, rgbOut, jmhOut);
    return jmhOut;
}

void limitingCorners(const Odt& p, CornerTable& rgbOut, CornerTable& jmhOut) {
    std::array<V3, kCornerCount> rgb{};
    std::array<V3, kCornerCount> jmh{};
    for (std::size_t i = 0; i < kCornerCount; ++i) {
        const V3 corner = cubeCorner(static_cast<int>(i));
        const double scale = p.peak / kRefLuminance;
        rgb[i] = {scale * corner[0], scale * corner[1], scale * corner[2]};
        jmh[i] = rgbToJMh(rgb[i], p.limit);
    }
    rotateCorners(rgb, jmh, rgbOut, jmhOut);
}

using HueTable = std::array<double, kTotalTableSize>;

HueTable buildHueTable(const std::array<double, kMaxSortedCorners>& sorted) {
    HueTable table{};
    const double spacing = kTableSize / kHueLimit;
    std::array<int, kMaxSortedCorners + 2> counts{};
    int lastIndex = 0;
    int minIndex = sorted[0] == 0.0 ? 0 : 1;
    for (std::size_t h = 0; h < kMaxSortedCorners; ++h) {
        int nominal = std::min(
            std::max(static_cast<int>(std::round(sorted[h] * spacing)), minIndex), kTableSize - 1);
        if (lastIndex == nominal) {
            if (h > 1 && counts[h - 2] != counts[h - 1] - 1) {
                counts[h - 1] -= 1;
            } else {
                nominal += 1;
            }
        }
        counts[h] = std::min(nominal, kTableSize - 1);
        minIndex = nominal;
        lastIndex = minIndex;
    }
    const auto interval = [&table](int samples, double lower, double upper, int base) {
        const double delta = (upper - lower) / samples;
        for (int i = 0; i < samples; ++i) {
            table[static_cast<std::size_t>(base) + static_cast<std::size_t>(i)] =
                lower + (i * delta);
        }
    };
    int total = 0;
    interval(counts[0], 0.0, sorted[0], total + 1);
    total += counts[0];
    for (std::size_t i = 1; i < kMaxSortedCorners; ++i) {
        const int samples = counts[i] - counts[i - 1];
        interval(samples, sorted[i - 1], sorted[i], total + 1);
        total += samples;
    }
    interval(kTableSize - total, sorted[kMaxSortedCorners - 1], kHueLimit, total + 1);
    table[0] = table[kBaseIndex + kTableSize - 1] - kHueLimit;
    table[kBaseIndex + kTableSize] = table[kBaseIndex] + kHueLimit;
    return table;
}

std::array<double, 2> displayCusp(double hue, const CornerTable& rgbCorners,
                                  const CornerTable& jmhCorners, const JMhParams& params,
                                  std::array<double, 2>& previous) {
    std::size_t upper = 1;
    for (std::size_t i = 1; i < kTotalCornerCount; ++i) {
        if (jmhCorners[i][2] > hue) {
            upper = i;
            break;
        }
    }
    const std::size_t lower = upper - 1;
    if (jmhCorners[lower][2] == hue) {
        return {jmhCorners[lower][0], jmhCorners[lower][1]};
    }
    const V3& a = rgbCorners[lower];
    const V3& b = rgbCorners[upper];
    double lowerT = static_cast<double>(upper) == previous[0] ? previous[1] : 0.0;
    double upperT = 1.0;
    const auto at = [&](double t) {
        return rgbToJMh(V3{lerp(a[0], b[0], t), lerp(a[1], b[1], t), lerp(a[2], b[2], t)}, params);
    };
    while ((upperT - lowerT) > kDisplayCuspTolerance) {
        const double t = (lowerT + upperT) / 2.0;
        const V3 jmh = at(t);
        const bool below = jmh[2] < jmhCorners[lower][2];
        const bool above = jmh[2] >= jmhCorners[upper][2];
        if (below || (!above && jmh[2] > hue)) {
            upperT = t;
        } else {
            lowerT = t;
        }
    }
    // The reference never updates `previous`; the search restarts from 0 for every hue.
    const V3 jmh = at((lowerT + upperT) / 2.0);
    return {jmh[0], jmh[1]};
}

std::array<V3, kTotalTableSize> gamutCuspTable(const Odt& p) {
    const CornerTable reach = reachCorners(p);
    CornerTable limitRgb{};
    CornerTable limitJmh{};
    limitingCorners(p, limitRgb, limitJmh);

    std::array<double, kMaxSortedCorners> sorted{};
    std::size_t idx = 0;
    std::size_t r = 1;
    std::size_t l = 1;
    while ((r < kCornerCount + 1 || l < kCornerCount + 1) && idx < kMaxSortedCorners) {
        const double reachHue = reach[r][2];
        const double limitHue = limitJmh[l][2];
        if (reachHue == limitHue) {
            sorted[idx] = reachHue;
            ++r;
            ++l;
        } else if (reachHue < limitHue) {
            sorted[idx] = reachHue;
            ++r;
        } else {
            sorted[idx] = limitHue;
            ++l;
        }
        ++idx;
    }
    const HueTable hues = buildHueTable(sorted);

    std::array<V3, kTotalTableSize> table{};
    std::array<double, 2> previous{0.0, 0.0};
    for (std::size_t i = kBaseIndex; i < kTotalTableSize; ++i) {
        const std::array<double, 2> jm =
            displayCusp(hues[i], limitRgb, limitJmh, p.limit, previous);
        table[i] = {jm[0], jm[1] * (1.0 + (kSmoothM * kSmoothCusps)), hues[i]};
    }
    table[0] = {table[kTableSize][0], table[kTableSize][1], hues[0]};
    table[kBaseIndex + kTableSize] = {table[kBaseIndex][0], table[kBaseIndex][1],
                                      hues[kBaseIndex + kTableSize]};
    return table;
}

bool anyBelowZero(const V3& rgb) {
    return rgb[0] < 0.0 || rgb[1] < 0.0 || rgb[2] < 0.0;
}

HueTable reachMTable(const JMhParams& params, double limitJMax) {
    HueTable table{};
    for (int i = 0; i < kTableSize; ++i) {
        const double hue = baseHueForPosition(i, kTableSize);
        constexpr double kRange = 50.0;
        constexpr double kMaximum = 1300.0;
        double low = 0.0;
        double high = low + kRange;
        bool outside = false;
        while (!outside && high < kMaximum) {
            outside = anyBelowZero(jmhToRgb(V3{limitJMax, high, hue}, params));
            if (!outside) {
                low = high;
                high += kRange;
            }
        }
        while (high - low > 1e-2) {
            const double sample = (high + low) / 2.0;
            if (anyBelowZero(jmhToRgb(V3{limitJMax, sample, hue}, params))) {
                high = sample;
            } else {
                low = sample;
            }
        }
        table[static_cast<std::size_t>(i) + static_cast<std::size_t>(kBaseIndex)] = high;
    }
    table[0] = table[kTableSize];
    table[kBaseIndex + kTableSize] = table[kBaseIndex];
    return table;
}

constexpr std::array<double, 5> kTestPositions{0.01, 0.1, 0.5, 0.8, 0.99};

bool gammaFits(const V3& cusp, const Odt& p, double topGammaInv) {
    const double threshold = lerp(cusp[0], p.limitJMax, kFocusGainBlend);
    const double focusJ = computeFocusJ(cusp[0], p.midJ, p.limitJMax);
    const double luminanceLimit = p.peak / kRefLuminance;
    return std::ranges::all_of(kTestPositions, [&](double position) {
        const double testJ = lerp(cusp[0], p.limitJMax, position);
        const double gain = focusGain(testJ, threshold, p.limitJMax, p.focusDist);
        const double jSource = solveJIntersect(testJ, cusp[1], focusJ, p.limitJMax, gain);
        const double slope = compressionSlope(jSource, focusJ, p.limitJMax, gain);
        const double jCusp = solveJIntersect(cusp[0], cusp[1], focusJ, p.limitJMax, gain);
        const double m = gamutBoundaryM(cusp[0], cusp[1], p.limitJMax, topGammaInv,
                                        p.lowerHullGammaInv, jSource, slope, jCusp);
        const V3 rgb = jmhToRgb(V3{jSource + (slope * m), m, cusp[2]}, p.limit);
        return rgb[0] > luminanceLimit || rgb[1] > luminanceLimit || rgb[2] > luminanceLimit;
    });
}

HueTable upperHullGammaTable(const std::array<V3, kTotalTableSize>& cusps, const Odt& p) {
    HueTable table{};
    for (std::size_t i = kBaseIndex; i < kBaseIndex + kTableSize; ++i) {
        double low = kGammaMinimum;
        double high = low + kGammaSearchStep;
        bool found = false;
        while (!found && high < kGammaMaximum) {
            found = gammaFits(cusps[i], p, 1.0 / high);
            if (!found) {
                low = high;
                high += kGammaSearchStep;
            }
        }
        while ((high - low) > kGammaAccuracy) {
            const double test = (high + low) / 2.0;
            if (gammaFits(cusps[i], p, 1.0 / test)) {
                high = test;
            } else {
                low = test;
            }
        }
        table[i] = 1.0 / high;
    }
    table[0] = table[kTableSize];
    table[kTableSize + kBaseIndex] = table[kBaseIndex];
    return table;
}

gpu::Float3x3 toGpu(const M3& m) {
    gpu::Float3x3 r{};
    for (std::size_t i = 0; i < 3; ++i) {
        r.rows[i] = {static_cast<float>(m[i][0]), static_cast<float>(m[i][1]),
                     static_cast<float>(m[i][2])};
    }
    return r;
}

} // namespace

gpu::AcesParams makeAcesParams(double peakLuminance, const color::RgbColorSpace& limitingPrimaries,
                               const color::RgbColorSpace& encodingPrimaries) {
    Odt p;
    p.peak = peakLuminance;
    p.input = makeJMhParams(color::kAcesAp0);
    p.reach = makeJMhParams(kAp1);
    p.limit = makeJMhParams(limitingPrimaries);
    p.ts = makeTsParams(peakLuminance);
    p.limitJMax = yToJ(peakLuminance, p.input);
    p.modelGammaInv = 1.0 / modelGamma();
    p.midJ = yToJ(p.ts.cT * kRefLuminance, p.input);
    p.focusDist = kFocusDistance + (kFocusDistance * kFocusDistanceScaling * p.ts.logPeak);
    p.lowerHullGammaInv = 1.0 / (1.14 + (0.07 * p.ts.logPeak));

    const HueTable reachM = reachMTable(p.reach, p.limitJMax);
    const std::array<V3, kTotalTableSize> cusps = gamutCuspTable(p);
    const HueTable gamma = upperHullGammaTable(cusps, p);

    int searchLower = 0;
    int searchUpper = 1;
    for (int i = kBaseIndex; i < kBaseIndex + kTableSize; ++i) {
        const int delta =
            i - huePositionInUniformTable(cusps[static_cast<std::size_t>(i)][2], kTotalTableSize);
        searchLower = std::min(searchLower, delta);
        searchUpper = std::max(searchUpper, delta + 1);
    }

    const M3 ap0ToAp1 = mul(rgbToXyzRows(color::kAcesAp0), xyzToRgb(kAp1));
    const auto f = [](double v) { return static_cast<float>(v); };
    gpu::AcesParams out{};
    // The working-space matrix is column-vector (engine convention); see aces.hpp.
    out.workingToAp0 = toGpu(color::kRec2020ToAp0.m);
    out.ap0ToAp1 = toGpu(ap0ToAp1);
    out.ap1ToAp0 = toGpu(invert(ap0ToAp1));
    out.inputRgbToCam16 = toGpu(p.input.rgbToCam16c);
    out.inputConeToAab = toGpu(p.input.coneToAab);
    out.limitAabToCone = toGpu(p.limit.aabToCone);
    out.limitCam16ToRgb = toGpu(p.limit.cam16cToRgb);
    out.inputFLn = f(p.input.fLn);
    out.inputCz = f(p.input.cz);
    out.inputInvCz = f(p.input.invCz);
    out.inputAWJ = f(p.input.aWJ);
    out.inputInvAWJ = f(p.input.invAWJ);
    out.limitInvCz = f(p.limit.invCz);
    out.peakLuminance = f(peakLuminance);
    out.tsNr = f(p.ts.nR);
    out.tsG = f(p.ts.g);
    out.tsT1 = f(p.ts.t1);
    out.tsS2 = f(p.ts.s2);
    out.tsM2 = f(p.ts.m2);
    out.forwardLimit = f(p.ts.forwardLimit);
    out.limitJMax = f(p.limitJMax);
    out.modelGammaInv = f(p.modelGammaInv);
    out.sat = f(std::max(0.2, kChromaExpand - (kChromaExpand * kChromaExpandFact * p.ts.logPeak)));
    out.satThr = f(kChromaExpandThr / peakLuminance);
    out.compr = f(kChromaCompress + (kChromaCompress * kChromaCompressFact * p.ts.logPeak));
    out.chromaCompressScale = f(std::pow(0.03379 * peakLuminance, 0.30596) - 0.45135);
    out.midJ = f(p.midJ);
    out.focusDist = f(p.focusDist);
    out.lowerHullGammaInv = f(p.lowerHullGammaInv);
    out.hueSearchLower = searchLower;
    out.hueSearchUpper = searchUpper;
    for (std::size_t i = 0; i < kTotalTableSize; ++i) {
        out.reachM[i] = f(reachM[i]);
        out.cusps[i] = {f(cusps[i][0]), f(cusps[i][1]), f(cusps[i][2])};
        out.upperHullGamma[i] = f(gamma[i]);
    }
    out.limitToEncoding = toGpu(color::rgbToRgb(limitingPrimaries, encodingPrimaries).m);
    out.workingToEncoding = toGpu(color::rgbToRgb(color::kRec2020, encodingPrimaries).m);
    out.agxInset = toGpu(color::detail::agxInset().m);
    out.agxOutset = toGpu(color::detail::agxOutset().m);
    out.agxMidOutput = f(color::detail::agxMidOutput());
    out.agxMidSlope = f(color::detail::agxMidSlope());
    return out;
}

} // namespace kagami::renderer::detail
