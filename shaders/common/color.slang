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

// CIE XYZ -> linear Rec.2020 (kagami::color::kXyzToRec2020), for the thin-film spectral fit.
static const float3x3 kXyzToRec2020 = float3x3(
    1.7166511880, -0.3556707838, -0.2533662814,
    -0.6666843518, 1.6164812366, 0.0157685458,
    0.0176398574, -0.0427706133, 0.9421031212);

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

// IEC 61966-2-1 sRGB code value in [0, 1] -> linear.
float3 srgbDecode(float3 x)
{
    return select(x <= 0.04045, x / 12.92, pow((x + 0.055) / 1.055, 2.4));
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

// SMPTE ST 2084 (PQ) EOTF: code value in [0, 1] -> absolute luminance in cd/m^2.
float pqDecode(float code)
{
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 4096.0 * 128.0;
    const float c1 = 3424.0 / 4096.0;
    const float c2 = 2413.0 / 4096.0 * 32.0;
    const float c3 = 2392.0 / 4096.0 * 32.0;
    float y = pow(saturate(code), 1.0 / m2);
    return 10000.0 * pow(max(y - c1, 0.0) / (c2 - c3 * y), 1.0 / m1);
}

// GLSL.std.450 PackHalf2x16 / UnpackHalf2x16: unlike f32tof16, they need no Float16 or Int16
// capability, which the device does not enable.
uint packHalfPair(float2 v)
{
    return spirv_asm { result:$$uint = OpExtInst glsl450 PackHalf2x16 $v };
}

float2 unpackHalfPair(uint v)
{
    return spirv_asm { result:$$float2 = OpExtInst glsl450 UnpackHalf2x16 $v };
}

// Rounds a non-negative `x` to one of its two neighboring f16 values, choosing the upper one with
// probability proportional to the distance from the lower: unbiased in expectation, so repeated
// small exponential-average increments do not drift. `u` is uniform in [0, 1).
float stochasticHalf(float x, float u)
{
    uint h = packHalfPair(float2(x, 0.0)) & 0xFFFF;
    float nearest = unpackHalfPair(h).x;
    if (nearest == x || x <= 0.0 || h >= 0x7BFF)
    {
        return nearest;
    }
    uint lo = nearest > x ? h - 1 : h;
    float a = unpackHalfPair(lo).x;
    float b = unpackHalfPair(lo + 1).x;
    return u * (b - a) < x - a ? b : a;
}
