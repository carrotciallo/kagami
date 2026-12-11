// SPDX-License-Identifier: Apache-2.0
// Microfacet and layer terms of the shared BSDF (docs/rendering.md §3.1), with no lobe mixing:
// GGX distribution and height-correlated Smith masking, spherical-cap VNDF sampling (Dupuy &
// Benyoub 2023), Schlick and exact dielectric Fresnel, the Charlie sheen distribution with the
// Estevez & Kulla 2017 shadowing fit, and Belcour & Barla 2017 thin-film iridescence.
// common/bsdf.slang composes them into lobes and re-exports this module.

import "common/color.slang";
import "common/sampling.slang";

static const float kBsdfMinCos = 1e-4;

// ---- GGX microfacet terms (alpha = perceptual roughness squared) ----

float ggxD(float nh, float a2)
{
    float d = nh * nh * (a2 - 1.0) + 1.0;
    return a2 / (kPi * d * d);
}

float smithLambda(float cosTheta, float a2)
{
    float c2 = max(cosTheta * cosTheta, kBsdfMinCos);
    return 0.5 * (-1.0 + sqrt(1.0 + a2 * (1.0 - c2) / c2));
}

float smithG1(float cosTheta, float a2)
{
    return 1.0 / (1.0 + smithLambda(cosTheta, a2));
}

// Height-correlated G2 for directions on either side of the macrosurface.
float smithG2(float nv, float nl, float a2)
{
    return 1.0 / (1.0 + smithLambda(abs(nv), a2) + smithLambda(abs(nl), a2));
}

// Visible-normal sample in the local frame (z = normal), Dupuy & Benyoub 2023 spherical caps, for
// roughness `alpha.x` along x and `alpha.y` along y.
float3 sampleVndf(float3 vLocal, float2 alpha, float2 u)
{
    float3 vh = normalize(float3(alpha.x * vLocal.x, alpha.y * vLocal.y, vLocal.z));
    float phi = 2.0 * kPi * u.x;
    float z = (1.0 - u.y) * (1.0 + vh.z) - vh.z;
    float sinTheta = sqrt(saturate(1.0 - z * z));
    float3 c = float3(sinTheta * cos(phi), sinTheta * sin(phi), z);
    float3 h = c + vh;
    return normalize(float3(alpha.x * h.x, alpha.y * h.y, max(h.z, 0.0)));
}

float3 sampleVndf(float3 vLocal, float alpha, float2 u)
{
    return sampleVndf(vLocal, float2(alpha), u);
}

float3 schlick(float3 f0, float3 f90, float cosTheta)
{
    float m = pow(saturate(1.0 - cosTheta), 5.0);
    return f0 + (f90 - f0) * m;
}

// Exact unpolarized Fresnel reflectance; `eta` = n_transmitted / n_incident. 1 on TIR.
float fresnelDielectric(float cosI, float eta)
{
    float sin2T = (1.0 - cosI * cosI) / (eta * eta);
    if (sin2T >= 1.0)
    {
        return 1.0;
    }
    float cosT = sqrt(1.0 - sin2T);
    float rs = (cosI - eta * cosT) / (cosI + eta * cosT);
    float rp = (eta * cosI - cosT) / (eta * cosI + cosT);
    return 0.5 * (rs * rs + rp * rp);
}

// ---- Sheen: Charlie distribution with the Estevez & Kulla 2017 shadowing fit ----

float charlieD(float nh, float alpha)
{
    float invAlpha = 1.0 / alpha;
    float sin2 = max(1.0 - nh * nh, 1e-7);
    return (2.0 + invAlpha) * pow(sin2, 0.5 * invAlpha) / (2.0 * kPi);
}

float charlieL(float x, float alpha)
{
    float t = (1.0 - alpha) * (1.0 - alpha);
    float a = lerp(25.3245, 21.5473, t);
    float b = lerp(3.32435, 3.82987, t);
    float c = lerp(0.16801, 0.19823, t);
    float d = lerp(-1.27393, -1.97760, t);
    float e = lerp(-4.85967, -4.32054, t);
    return a / (1.0 + b * pow(x, c)) + d * x + e;
}

float charlieLambda(float cosTheta, float alpha)
{
    float c = saturate(abs(cosTheta));
    return c < 0.5 ? exp(charlieL(c, alpha)) : exp(2.0 * charlieL(0.5, alpha) - charlieL(1.0 - c, alpha));
}

// Sheen BRDF of a white layer times cos(theta_l): D * G2 / (4 n·v n·l) * n·l.
float charlieLobe(float nv, float nl, float nh, float alpha)
{
    float g = 1.0 / (1.0 + charlieLambda(nv, alpha) + charlieLambda(nl, alpha));
    return charlieD(nh, alpha) * g / (4.0 * nv);
}

// ---- Thin-film iridescence (Belcour & Barla 2017), as the KHR_materials_iridescence sample ----

// Fourier transform of the CIE 1931 observer, Gaussian fit; result in linear Rec.2020.
float3 evalSensitivity(float opd, float3 shift)
{
    float phase = 2.0 * kPi * opd * 1e-9;
    float3 val = float3(5.4856e-13, 4.4201e-13, 5.2481e-13);
    float3 pos = float3(1.6810e6, 1.7953e6, 2.2084e6);
    float3 var = float3(4.3278e9, 9.3046e9, 6.6121e9);
    float3 xyz = val * sqrt(2.0 * kPi * var) * cos(pos * phase + shift) * exp(-phase * phase * var);
    xyz.x += 9.7470e-14 * sqrt(2.0 * kPi * 4.5282e9) * cos(2.2399e6 * phase + shift.x) *
             exp(-4.5282e9 * phase * phase);
    return mul(kXyzToRec2020, xyz / 1.0685e-7);
}

float iorToF0(float ior, float outside)
{
    float r = (ior - outside) / (ior + outside);
    return r * r;
}

float3 iorToF0(float3 ior, float outside)
{
    float3 r = (ior - outside) / (ior + outside);
    return r * r;
}

// Reflectance of a film of `thickness` nm and index `filmIor` in air over a base of reflectance
// `baseF0`, at cos(theta) = `cosTheta` on the film.
float3 iridescenceFresnel(float cosTheta, float filmIor, float thickness, float3 baseF0)
{
    // The film fades out towards zero thickness, where it must not change the base.
    float ior = lerp(1.0, filmIor, smoothstep(0.0, 30.0, thickness));
    float sin2T = (1.0 - cosTheta * cosTheta) / (ior * ior);
    if (sin2T >= 1.0)
    {
        return float3(1.0);
    }
    float cosT = sqrt(1.0 - sin2T);
    float r12 = schlick(float3(iorToF0(ior, 1.0)), float3(1.0), cosTheta).x;
    float t121 = 1.0 - r12;
    float phi12 = ior < 1.0 ? kPi : 0.0;
    float phi21 = kPi - phi12;
    float3 sqrtF0 = sqrt(clamp(baseF0, float3(0.0), float3(0.9999)));
    float3 baseIor = (1.0 + sqrtF0) / (1.0 - sqrtF0);
    float3 r23 = schlick(iorToF0(baseIor, ior), float3(1.0), cosT);
    float3 phi23 = select(baseIor < ior, float3(kPi), float3(0.0));
    float opd = 2.0 * ior * thickness * cosT;
    float3 phi = phi21 + phi23;
    float3 r123 = clamp(r12 * r23, float3(1e-5), float3(0.9999));
    float3 r123Amplitude = sqrt(r123);
    float3 rs = t121 * t121 * r23 / (1.0 - r123);
    float3 result = r12 + rs;
    float3 cm = rs - t121;
    for (uint m = 1; m <= 2; ++m)
    {
        cm *= r123Amplitude;
        result += cm * 2.0 * evalSensitivity(float(m) * opd, float(m) * phi);
    }
    return max(result, float3(0.0));
}
