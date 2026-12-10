// SPDX-License-Identifier: Apache-2.0
// Shared BSDF of every shading path (docs/rendering.md §3.1): Lambert diffuse plus GGX specular
// (height-correlated Smith G2, spherical-cap VNDF sampling) with KHR_materials_specular F0/F90
// and Turquin 2019 energy compensation, and a rough dielectric interface for transmission
// (Walter 2007, exact Fresnel and total internal reflection) compensated by its directional
// albedo E_t. The compensation LUTs are written once by bsdf_luts.slang from this same code.
//
// Conventions: `v` points from the surface to the viewer, `l` towards the light; directions are
// world space and the shading normal faces `v`. Evaluations return BSDF * |cos(theta_l)|.

import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/material.slang";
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

// Visible-normal sample in the local frame (z = normal), Dupuy & Benyoub 2023 spherical caps.
float3 sampleVndf(float3 vLocal, float alpha, float2 u)
{
    float3 vh = normalize(float3(alpha * vLocal.x, alpha * vLocal.y, vLocal.z));
    float phi = 2.0 * kPi * u.x;
    float z = (1.0 - u.y) * (1.0 + vh.z) - vh.z;
    float sinTheta = sqrt(saturate(1.0 - z * z));
    float3 c = float3(sinTheta * cos(phi), sinTheta * sin(phi), z);
    float3 h = c + vh;
    return normalize(float3(alpha * h.x, alpha * h.y, max(h.z, 0.0)));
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

// ---- Compensation LUTs (layout: scene.json kBsdfLut*) ----

// cos(theta_v) axis: cell centers. Roughness axis: endpoints included, so roughness 1 is
// tabulated exactly (its E_ss falls steeply there).
float lutCoord(float x)
{
    return clamp(x * float(kBsdfLutSize) - 0.5, 0.0, float(kBsdfLutSize - 1));
}

float lutRoughnessCoord(float roughness)
{
    return clamp(roughness * float(kBsdfLutSize - 1), 0.0, float(kBsdfLutSize - 1));
}

float lutRoughness(uint index)
{
    return float(index) / float(kBsdfLutSize - 1);
}

// Directional albedo split of a white GGX lobe: E_spec = A * F0 + B * F90.
float2 dfgLut(float* luts, float nv, float roughness)
{
    float x = lutCoord(nv);
    float y = lutRoughnessCoord(roughness);
    uint x0 = uint(x);
    uint y0 = uint(y);
    uint x1 = min(x0 + 1, kBsdfLutSize - 1);
    uint y1 = min(y0 + 1, kBsdfLutSize - 1);
    float fx = x - float(x0);
    float fy = y - float(y0);
    float2 v00 = float2(luts[2 * (y0 * kBsdfLutSize + x0)], luts[2 * (y0 * kBsdfLutSize + x0) + 1]);
    float2 v10 = float2(luts[2 * (y0 * kBsdfLutSize + x1)], luts[2 * (y0 * kBsdfLutSize + x1) + 1]);
    float2 v01 = float2(luts[2 * (y1 * kBsdfLutSize + x0)], luts[2 * (y1 * kBsdfLutSize + x0) + 1]);
    float2 v11 = float2(luts[2 * (y1 * kBsdfLutSize + x1)], luts[2 * (y1 * kBsdfLutSize + x1) + 1]);
    return lerp(lerp(v00, v10, fx), lerp(v01, v11, fx), fy);
}

uint transmissionLutIndex(uint exiting, uint iorIndex, uint roughness, uint nv)
{
    return kBsdfLutTransmissionOffset +
           ((exiting * kBsdfLutIorCount + iorIndex) * kBsdfLutSize + roughness) * kBsdfLutSize + nv;
}

float lutIor(uint index)
{
    return 1.0 + 2.0 * float(index) / float(kBsdfLutIorCount - 1);
}

// Directional albedo (reflection + transmission) of the single-scattering dielectric interface.
float transmissionLut(float* luts, float nv, float roughness, float ior, bool exiting)
{
    float x = lutCoord(nv);
    float y = lutRoughnessCoord(roughness);
    float z = clamp((ior - 1.0) * 0.5 * float(kBsdfLutIorCount - 1), 0.0, float(kBsdfLutIorCount - 1));
    uint3 p0 = uint3(float3(x, y, z));
    uint3 p1 = min(p0 + 1, uint3(kBsdfLutSize - 1, kBsdfLutSize - 1, kBsdfLutIorCount - 1));
    float3 f = float3(x, y, z) - float3(p0);
    uint e = exiting ? 1 : 0;
    float c000 = luts[transmissionLutIndex(e, p0.z, p0.y, p0.x)];
    float c100 = luts[transmissionLutIndex(e, p0.z, p0.y, p1.x)];
    float c010 = luts[transmissionLutIndex(e, p0.z, p1.y, p0.x)];
    float c110 = luts[transmissionLutIndex(e, p0.z, p1.y, p1.x)];
    float c001 = luts[transmissionLutIndex(e, p1.z, p0.y, p0.x)];
    float c101 = luts[transmissionLutIndex(e, p1.z, p0.y, p1.x)];
    float c011 = luts[transmissionLutIndex(e, p1.z, p1.y, p0.x)];
    float c111 = luts[transmissionLutIndex(e, p1.z, p1.y, p1.x)];
    float c0 = lerp(lerp(c000, c100, f.x), lerp(c010, c110, f.x), f.y);
    float c1 = lerp(lerp(c001, c101, f.x), lerp(c011, c111, f.x), f.y);
    return max(lerp(c0, c1, f.z), 1e-3);
}

// ---- Material decomposition ----

// Lobe weights and Fresnel parameters of one shading point seen from `v`.
struct BsdfLobes
{
    float alpha;
    float3 f0;          // Reflection lobe of the opaque part (metal + opaque dielectric).
    float3 f90;
    float3 compensation; // Turquin factor 1 + F0 (1 / E_ss - 1).
    float3 diffuse;      // Lambert albedo, already scaled by (1 - E_spec) of the dielectric.
    float opaque;        // Weight of the GGX reflection lobe's Fresnel (metal + opaque dielectric).
    float dielectric;    // Weight of the transmissive dielectric interface: (1 - metallic) * transmission.
    float eta;           // n_transmitted / n_incident at this interface.
    float transmissionAlbedo; // E_t of the interface seen from v.
    float3 tint;         // Base color applied to transmitted light.
    float probDiffuse;
    float probReflect;
    float probDielectric;
};

// `inside` is true when `v` lies inside the transmissive volume (the ray hit a back face).
BsdfLobes decompose(float* luts, MaterialSample m, float nv, bool inside)
{
    BsdfLobes b;
    b.alpha = m.roughness * m.roughness;
    float transmission = m.transmission * (1.0 - m.metallic);
    float f0Ior = pow((m.ior - 1.0) / (m.ior + 1.0), 2.0);
    float3 f0Dielectric = min(f0Ior * m.specularColor, float3(1.0)) * m.specular;
    float3 f90Dielectric = float3(m.specular);
    float2 ab = dfgLut(luts, nv, m.roughness);
    float ess = max(ab.x + ab.y, 1e-3);
    float3 eSpecDielectric = (ab.x * f0Dielectric + ab.y * f90Dielectric) *
                             (1.0 + f0Dielectric * (1.0 / ess - 1.0));
    float opaqueDielectric = (1.0 - m.metallic) * (1.0 - m.transmission);
    // One GGX reflection lobe whose Fresnel blends the metal and the opaque dielectric.
    float opaque = m.metallic + opaqueDielectric;
    b.opaque = opaque;
    b.f0 = opaque > 0.0 ? (m.metallic * m.baseColor + opaqueDielectric * f0Dielectric) / opaque
                        : float3(0.0);
    b.f90 = opaque > 0.0 ? (m.metallic + opaqueDielectric * f90Dielectric) / opaque : float3(0.0);
    b.compensation = 1.0 + b.f0 * (1.0 / ess - 1.0);
    b.diffuse = opaqueDielectric * m.baseColor * saturate(1.0 - eSpecDielectric);
    b.dielectric = transmission;
    b.eta = inside ? 1.0 / m.ior : m.ior;
    b.transmissionAlbedo = transmission > 0.0 ? transmissionLut(luts, nv, m.roughness, m.ior, inside) : 1.0;
    b.tint = m.baseColor;

    float3 eReflect = opaque * (ab.x * b.f0 + ab.y * b.f90) * b.compensation;
    float wDiffuse = luminance(b.diffuse);
    float wReflect = luminance(eReflect);
    float wDielectric = transmission;
    float total = wDiffuse + wReflect + wDielectric;
    if (total <= 0.0)
    {
        b.probDiffuse = 1.0;
        b.probReflect = 0.0;
        b.probDielectric = 0.0;
        return b;
    }
    b.probDiffuse = wDiffuse / total;
    b.probReflect = wReflect / total;
    b.probDielectric = wDielectric / total;
    return b;
}

float3 toLocal(float3 d, float3 t, float3 bt, float3 n)
{
    return float3(dot(d, t), dot(d, bt), dot(d, n));
}

// BSDF * |cos(theta_l)| for `l` on the reflection side, split for demodulation (Charter §10.4).
struct BsdfValue
{
    float3 diffuse;
    float3 specular;
};

// evaluateBsdf with the lobes of (m, v) already decomposed, for callers that evaluate many `l`.
BsdfValue evaluateLobes(BsdfLobes b, float3 n, float3 v, float3 l)
{
    BsdfValue r;
    r.diffuse = float3(0.0);
    r.specular = float3(0.0);
    float nv = dot(n, v);
    float nl = dot(n, l);
    if (nv <= kBsdfMinCos || nl <= kBsdfMinCos)
    {
        return r;
    }
    float3 h = normalize(v + l);
    float nh = saturate(dot(n, h));
    float vh = saturate(dot(v, h));
    float a2 = b.alpha * b.alpha;
    float dg = ggxD(nh, a2) * smithG2(nv, nl, a2) / (4.0 * nv * nl);
    float3 fresnel = b.opaque * schlick(b.f0, b.f90, vh) * b.compensation;
    float dielectricReflect = b.dielectric * fresnelDielectric(vh, b.eta) / b.transmissionAlbedo;
    r.specular = (fresnel + dielectricReflect) * dg * nl;
    r.diffuse = b.diffuse * (nl / kPi);
    return r;
}

BsdfValue evaluateBsdf(float* luts, MaterialSample m, float3 v, float3 l, bool inside)
{
    return evaluateLobes(decompose(luts, m, dot(m.normal, v), inside), m.normal, v, l);
}

// bsdfPdf with the lobes of (m, v) already decomposed.
float lobesPdf(BsdfLobes b, float3 n, float3 v, float3 l)
{
    float nv = dot(n, v);
    float nl = dot(n, l);
    if (nv <= kBsdfMinCos || abs(nl) <= kBsdfMinCos)
    {
        return 0.0;
    }
    float a2 = b.alpha * b.alpha;
    float g1 = smithG1(nv, a2);
    float pdf = 0.0;
    if (nl > 0.0)
    {
        float3 h = normalize(v + l);
        float nh = saturate(dot(n, h));
        float vh = saturate(dot(v, h));
        float reflectPdf = g1 * ggxD(nh, a2) / (4.0 * nv);
        pdf += b.probDiffuse * nl / kPi;
        pdf += b.probReflect * reflectPdf;
        pdf += b.probDielectric * fresnelDielectric(vh, b.eta) * reflectPdf;
        return pdf;
    }
    // Refraction: generalized half vector of the interface (Walter 2007).
    float3 h = -normalize(v + b.eta * l);
    if (dot(h, n) < 0.0)
    {
        h = -h;
    }
    float vh = dot(v, h);
    float lh = dot(l, h);
    if (vh <= 0.0 || lh >= 0.0)
    {
        return 0.0;
    }
    float denom = vh + b.eta * lh;
    float jacobian = b.eta * b.eta * abs(lh) / (denom * denom);
    float hPdf = g1 * vh * ggxD(saturate(dot(n, h)), a2) / nv;
    return b.probDielectric * (1.0 - fresnelDielectric(vh, b.eta)) * hPdf * jacobian;
}

// Solid-angle pdf with which sampleBsdf produces `l` (any side), for MIS.
float bsdfPdf(float* luts, MaterialSample m, float3 v, float3 l, bool inside)
{
    return lobesPdf(decompose(luts, m, dot(m.normal, v), inside), m.normal, v, l);
}

struct BsdfSample
{
    float3 direction;
    float3 weight; // BSDF * |cos| / pdf.
    float pdf;     // Mixture pdf, for MIS.
    bool transmitted;
};

// One-sample MIS over the lobes. `u.x` picks the lobe, `u.yz` sample it. Returns pdf 0 when the
// sample is invalid.
BsdfSample sampleBsdf(float* luts, MaterialSample m, float3 v, float3 u, bool inside)
{
    BsdfSample s;
    s.direction = float3(0.0);
    s.weight = float3(0.0);
    s.pdf = 0.0;
    s.transmitted = false;
    float3 n = m.normal;
    float nv = dot(n, v);
    if (nv <= kBsdfMinCos)
    {
        return s;
    }
    BsdfLobes b = decompose(luts, m, nv, inside);
    float3 t;
    float3 bt;
    basis(n, t, bt);
    float3 vLocal = toLocal(v, t, bt, n);
    float a2 = b.alpha * b.alpha;

    if (u.x < b.probDiffuse)
    {
        s.direction = sampleCosineHemisphere(n, u.yz);
    }
    else
    {
        float3 hLocal = sampleVndf(vLocal, b.alpha, u.yz);
        float3 h = t * hLocal.x + bt * hLocal.y + n * hLocal.z;
        float vh = dot(v, h);
        if (vh <= 0.0)
        {
            return s;
        }
        bool dielectricLobe = u.x >= b.probDiffuse + b.probReflect;
        if (dielectricLobe)
        {
            // Choose reflection or refraction by Fresnel; the lobe pick reuses u.x.
            float pick = (u.x - b.probDiffuse - b.probReflect) / max(b.probDielectric, 1e-6);
            float fresnel = fresnelDielectric(vh, b.eta);
            if (pick >= fresnel)
            {
                float3 l = refract(-v, h, 1.0 / b.eta);
                float nl = dot(n, l);
                if (nl >= -kBsdfMinCos)
                {
                    return s;
                }
                // Only the dielectric lobe refracts: its weight is G2 / G1 / E_t over the lobe pick.
                s.direction = l;
                s.transmitted = true;
                s.pdf = bsdfPdf(luts, m, v, l, inside);
                float g = smithG2(nv, nl, a2) / smithG1(nv, a2);
                s.weight = b.tint * (g / (b.transmissionAlbedo * b.probDielectric));
                return s;
            }
        }
        s.direction = reflect(-v, h);
    }
    float nl = dot(n, s.direction);
    if (nl <= kBsdfMinCos)
    {
        return s;
    }
    s.pdf = bsdfPdf(luts, m, v, s.direction, inside);
    if (s.pdf <= 0.0)
    {
        return s;
    }
    BsdfValue f = evaluateBsdf(luts, m, v, s.direction, inside);
    s.weight = (f.diffuse + f.specular) / s.pdf;
    return s;
}

// The specular and diffuse directional albedos the denoiser demodulates by (Charter §10.4).
float3 specularAlbedo(float* luts, MaterialSample m, float nv)
{
    BsdfLobes b = decompose(luts, m, nv, false);
    float2 ab = dfgLut(luts, nv, m.roughness);
    return b.opaque * (ab.x * b.f0 + ab.y * b.f90) * b.compensation;
}

// Diffuse-only denoiser contract (docs/rendering.md §6.1): feed the opaque Lambert albedo
// from decompose(). Divide by its binary16 value, exactly as written to the RGBA16F
// guide. Remodulation must load that guide, not derive the factor from the material again.
struct DiffuseSignal
{
    float3 factor;
    float3 demodulated;
};

DiffuseSignal demodulateDiffuse(float3 radiance, float3 diffuseAlbedo)
{
    float3 clamped = max(diffuseAlbedo, float3(1e-3));
    // Keep 32-bit shader arithmetic and don't require the optional Float16 capability.
    float3 factor = spirv_asm { result:$$float3 = OpQuantizeToF16 $clamped };
    DiffuseSignal signal;
    signal.factor = factor;
    signal.demodulated = radiance / factor;
    return signal;
}

float3 remodulateDiffuse(float3 demodulated, float3 storedFactor)
{
    return demodulated * storedFactor;
}
