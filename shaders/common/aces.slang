// SPDX-License-Identifier: Apache-2.0
// ACES 2.0 Output Transform, forward direction, ported from the ASWF aces-core reference
// (github.com/aces-aswf/aces-core, commit 069b0bc3, lib/Lib.Academy.OutputTransform.ctl and
// lib/Lib.Academy.Tonescale.ctl; Apache-2.0, Copyright Contributors to the ACES Project).
// Parameters and tables come from engine/renderer/src/aces.cpp (init_ODTParams). Matrices keep
// the reference's row-vector convention: mul(rgb, m).

import "kagami/shader_lib/aces.slang";

static const float kAcesRefLuminance = 100.0;
static const float kAcesCamNlOffset = 0.2713 * 100.0;
static const float kAcesJScale = 100.0;
static const float kAcesTableHues = 360.0;
static const int kAcesUniformSize = 360;
static const int kAcesBaseIndex = 1;
static const float kAcesSmoothCusps = 0.12;
static const float kAcesCuspMidBlend = 1.3;
static const float kAcesFocusGainBlend = 0.3;
static const float kAcesCompressionThreshold = 0.75;

float acesWrapTo360(float hue)
{
    float y = fmod(hue, 360.0);
    if (y < 0.0)
    {
        y += 360.0;
    }
    return (y >= 0.0 && y < 360.0) ? y : 0.0;
}

int acesHuePosition(float hue, int tableSize)
{
    return clamp(int(acesWrapTo360(hue) / kAcesTableHues * float(tableSize)), 0, tableSize - 1);
}

float acesCompressFwd(float v)
{
    float f = pow(abs(v), 0.42);
    float r = f / (kAcesCamNlOffset + f);
    return v < 0.0 ? -r : r;
}

float acesCompressInvUnsigned(float ra)
{
    float limited = min(ra, 0.99);
    return pow((kAcesCamNlOffset * limited) / (1.0 - limited), 1.0 / 0.42);
}

float acesCompressInv(float v)
{
    float r = acesCompressInvUnsigned(abs(v));
    return v < 0.0 ? -r : r;
}

float3 acesRgbToJMh(float3 rgb, AcesParams* p)
{
    float3 m = mul(rgb, p.inputRgbToCam16);
    float3 a = float3(acesCompressFwd(m.x), acesCompressFwd(m.y), acesCompressFwd(m.z));
    float3 aab = mul(a, p.inputConeToAab);
    if (aab.x <= 0.0)
    {
        return float3(0.0);
    }
    float j = kAcesJScale * pow(aab.x, p.inputCz);
    float hue = (aab.y == 0.0 && aab.z == 0.0) ? 0.0 : acesWrapTo360(degrees(atan2(aab.z, aab.y)));
    return float3(j, sqrt(aab.y * aab.y + aab.z * aab.z), hue);
}

float3 acesJMhToLimitRgb(float3 jmh, AcesParams* p)
{
    float h = radians(jmh.z);
    float a = pow(jmh.x * (1.0 / kAcesJScale), p.limitInvCz);
    float3 aab = float3(a, jmh.y * cos(h), jmh.y * sin(h));
    float3 cone = mul(aab, p.limitAabToCone);
    float3 rgb = float3(acesCompressInv(cone.x), acesCompressInv(cone.y), acesCompressInv(cone.z));
    return mul(rgb, p.limitCam16ToRgb);
}

float acesJToY(float j, AcesParams* p)
{
    float a = pow(abs(j) * (1.0 / kAcesJScale), p.inputInvCz);
    return acesCompressInvUnsigned(p.inputAWJ * a) / p.inputFLn;
}

float acesYToJ(float y, AcesParams* p)
{
    float f = pow(abs(y) * p.inputFLn, 0.42);
    float ra = f / (kAcesCamNlOffset + f);
    float j = kAcesJScale * pow(ra * p.inputInvAWJ, p.inputCz);
    return y < 0.0 ? -j : j;
}

float acesTonescaleFwd(float x, AcesParams* p)
{
    float f = p.tsM2 * pow(max(0.0, x) / (x + p.tsS2), p.tsG);
    float h = max(0.0, f * f / (f + p.tsT1));
    return h * p.tsNr;
}

float acesReachM(float hue, AcesParams* p)
{
    int base = acesHuePosition(hue, kAcesUniformSize);
    float t = hue - float(base);
    int lo = base + kAcesBaseIndex;
    return lerp(p.reachM[lo], p.reachM[lo + 1], t);
}

float acesToe(float x, float limit, float k1In, float k2In)
{
    if (x > limit)
    {
        return x;
    }
    float k2 = max(k2In, 0.001);
    float k1 = sqrt(k1In * k1In + k2 * k2);
    float k3 = (limit + k1) / (limit + k2);
    float minusB = k3 * x - k1;
    float minusC = k2 * k3 * x;
    return 0.5 * (minusB + sqrt(minusB * minusB + 4.0 * minusC));
}

float acesChromaCompressNorm(float hue, float scale)
{
    float hr = radians(hue);
    float a = cos(hr);
    float b = sin(hr);
    float cos2 = a * a - b * b;
    float sin2 = 2.0 * a * b;
    float cos3 = 4.0 * a * a * a - 3.0 * a;
    float sin3 = 3.0 * b - 4.0 * b * b * b;
    float m = 11.34072 * a + 16.46899 * cos2 + 7.88380 * cos3 + 14.66441 * b - 6.37224 * sin2 +
              9.19364 * sin3 + 77.12896;
    return m * scale;
}

float3 acesChromaCompressFwd(float3 jmh, float tonemappedJ, AcesParams* p)
{
    float j = jmh.x;
    float m = jmh.y;
    float h = jmh.z;
    float compressed = m;
    if (m != 0.0)
    {
        float nJ = tonemappedJ / p.limitJMax;
        float snJ = max(0.0, 1.0 - nJ);
        float norm = acesChromaCompressNorm(h, p.chromaCompressScale);
        float limit = pow(nJ, p.modelGammaInv) * acesReachM(h, p) / norm;
        compressed = m * pow(tonemappedJ / j, p.modelGammaInv) / norm;
        compressed = limit - acesToe(limit - compressed, limit - 0.001, snJ * p.sat, sqrt(nJ * nJ + p.satThr));
        compressed = acesToe(compressed, limit, nJ * p.compr, snJ);
        compressed *= norm;
    }
    return float3(tonemappedJ, compressed, h);
}

float acesSolveJIntersect(float j, float m, float focusJ, float maxJ, float slopeGain)
{
    float mScaled = m / slopeGain;
    float a = mScaled / focusJ;
    if (j < focusJ)
    {
        float b = 1.0 - mScaled;
        float c = -j;
        return -2.0 * c / (b + sqrt(b * b - 4.0 * a * c));
    }
    float b = -(1.0 + mScaled + maxJ * a);
    float c = maxJ * mScaled + j;
    return -2.0 * c / (b - sqrt(b * b - 4.0 * a * c));
}

float acesLineBoundaryM(float jAxis, float slope, float invGamma, float jMax, float mMax, float jReference)
{
    float shifted = jReference * pow(jAxis / jReference, invGamma);
    return shifted * mMax / (jMax - slope * mMax);
}

float2 acesCusp(float hue, AcesParams* p)
{
    int low = 0;
    int high = kAcesBaseIndex + kAcesUniformSize;
    int i = acesHuePosition(hue, kAcesUniformSize) + kAcesBaseIndex;
    while (low + 1 < high)
    {
        if (hue > p.cusps[i].z)
        {
            low = i;
        }
        else
        {
            high = i;
        }
        i = (low + high) / 2;
    }
    float3 lo = p.cusps[high - 1];
    float3 hi = p.cusps[high];
    float t = (hue - lo.z) / (hi.z - lo.z);
    return float2(lerp(lo.x, hi.x, t), lerp(lo.y, hi.y, t));
}

float acesUpperHullGammaInv(float hue, AcesParams* p)
{
    int i = min(kAcesBaseIndex + acesHuePosition(hue, int(kAcesTableSize)), int(kAcesTableSize) - 1);
    int lo = max(kAcesBaseIndex, i + p.hueSearchLower);
    int hi = min(kAcesBaseIndex + kAcesUniformSize, i + p.hueSearchUpper);
    while (lo + 1 < hi)
    {
        if (hue > p.cusps[i].z)
        {
            lo = i;
        }
        else
        {
            hi = i;
        }
        i = (lo + hi) / 2;
    }
    hi = max(1, hi);
    // The reference weights by the hue difference itself (tables are ~1 degree apart).
    float t = hue - p.cusps[hi - 1].z;
    return lerp(p.upperHullGamma[hi - 1], p.upperHullGamma[hi], t);
}

float3 acesGamutCompressFwd(float3 jmh, AcesParams* p)
{
    float j = jmh.x;
    float m = jmh.y;
    float h = jmh.z;
    if (j <= 0.0)
    {
        return float3(0.0, 0.0, h);
    }
    if (m < 0.0 || j > p.limitJMax)
    {
        return float3(j, 0.0, h);
    }
    float2 cusp = acesCusp(h, p);
    float gammaTopInv = acesUpperHullGammaInv(h, p);
    float focusJ = lerp(cusp.x, p.midJ, min(1.0, kAcesCuspMidBlend - (cusp.x / p.limitJMax)));
    float threshold = lerp(cusp.x, p.limitJMax, kAcesFocusGainBlend);

    float gain = p.limitJMax * p.focusDist;
    if (j > threshold)
    {
        float adjustment = log10((p.limitJMax - threshold) / max(0.0001, p.limitJMax - j));
        gain *= adjustment * adjustment + 1.0;
    }
    float jSource = acesSolveJIntersect(j, m, focusJ, p.limitJMax, gain);
    float direction = jSource < focusJ ? jSource : p.limitJMax - jSource;
    float slope = direction * (jSource - focusJ) / (focusJ * gain);
    float jCusp = acesSolveJIntersect(cusp.x, cusp.y, focusJ, p.limitJMax, gain);

    float lower = acesLineBoundaryM(jSource, slope, p.lowerHullGammaInv, cusp.x, cusp.y, jCusp);
    float upper = acesLineBoundaryM(p.limitJMax - jSource, -slope, gammaTopInv, p.limitJMax - cusp.x,
                                    cusp.y, p.limitJMax - jCusp);
    float s = kAcesSmoothCusps * cusp.y;
    float hs = max(s - abs(lower - upper), 0.0) / s;
    float boundary = min(lower, upper) - hs * hs * hs * s * (1.0 / 6.0);
    if (boundary <= 0.0)
    {
        return float3(j, 0.0, h);
    }
    float reach = acesLineBoundaryM(jSource, slope, p.modelGammaInv, p.limitJMax, acesReachM(h, p), p.limitJMax);

    float remapped = m;
    float proportion = max(boundary / reach, kAcesCompressionThreshold);
    float limitM = proportion * boundary;
    if (m > limitM && proportion < 1.0)
    {
        float gamutOffset = boundary - limitM;
        float reachOffset = reach - limitM;
        float scale = reachOffset / ((reachOffset / gamutOffset) - 1.0);
        float nd = (m - limitM) / scale;
        remapped = limitM + scale * nd / (1.0 + nd);
    }
    return float3(jSource + remapped * slope, remapped, h);
}

// ACES2065-1 (AP0) -> display-linear RGB in the limiting primaries, 1.0 = 100 cd/m^2.
float3 acesOutputTransformFwd(float3 aces, AcesParams* p)
{
    float3 ap1 = clamp(mul(aces, p.ap0ToAp1), 0.0, p.forwardLimit);
    float3 jmh = acesRgbToJMh(mul(ap1, p.ap1ToAp0), p);
    float tonemappedY = acesTonescaleFwd(acesJToY(jmh.x, p) / kAcesRefLuminance, p);
    float3 compressed = acesChromaCompressFwd(jmh, acesYToJ(tonemappedY, p), p);
    return acesJMhToLimitRgb(acesGamutCompressFwd(compressed, p), p);
}
