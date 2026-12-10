// SPDX-License-Identifier: Apache-2.0
// Color conventions shared by the passes (Charter §11). Constants are derived from the published
// chromaticities exactly as kagami/core/color.hpp does; renderer tests compare GPU results with
// the CPU matrices.

// Linear Rec.709 -> linear Rec.2020 (Charter §11.1), applied after sampling sRGB textures.
static const float3x3 kRec709ToRec2020 = float3x3(
    0.6274038959, 0.3292830384, 0.0433130657,
    0.0690972894, 0.9195403951, 0.0113623156,
    0.0163914389, 0.0880133079, 0.8955952532);

// Its inverse, for quantities defined per Rec.709 channel (physical-sky coefficients).
static const float3x3 kRec2020ToRec709 = float3x3(
    1.6604910023, -0.5876411389, -0.0728498633,
    -0.1245504746, 1.1328998971, -0.0083494226,
    -0.0181507634, -0.1005788980, 1.1187296614);

// Luminance (CIE Y) of linear Rec.2020.
static const float3 kRec2020Luminance = float3(0.2627002120, 0.6779980715, 0.0593017165);

float3 rec709ToRec2020(float3 rgb)
{
    return mul(kRec709ToRec2020, rgb);
}

float3 rec2020ToRec709(float3 rgb)
{
    return mul(kRec2020ToRec709, rgb);
}

float luminance(float3 rec2020)
{
    return dot(kRec2020Luminance, rec2020);
}

// IEC 61966-2-1 sRGB encoding of a linear value in [0, 1].
float srgbEncode(float x)
{
    x = saturate(x);
    return x <= 0.0031308 ? 12.92 * x : 1.055 * pow(x, 1.0 / 2.4) - 0.055;
}

// SMPTE ST 2084 (PQ) inverse EOTF: absolute luminance in cd/m^2 -> code value in [0, 1].
float pqEncode(float nits)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 4096.0 * 32.0;
    const float c3 = 2392.0 / 4096.0 * 32.0;
    float y = pow(saturate(nits / 10000.0), m1);
    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}
