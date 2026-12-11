// SPDX-License-Identifier: Apache-2.0
// Shared BSDF of every shading path (docs/rendering.md §3.1): Lambert diffuse plus GGX specular
// (height-correlated Smith G2, spherical-cap VNDF sampling) with KHR_materials_specular F0/F90
// and Turquin 2019 energy compensation, and a rough dielectric interface for transmission
// (Walter 2007, exact Fresnel and total internal reflection) compensated by its directional
// albedo E_t, under the layered lobes of §3.1 (clearcoat, sheen, anisotropy, iridescence and
// thin-walled diffuse transmission). The microfacet terms live in common/microfacet.slang, which
// this module re-exports. The compensation LUTs are written once by bsdf_luts.slang from this
// same code.
//
// Conventions: `v` points from the surface to the viewer, `l` towards the light; directions are
// world space and the shading normal faces `v`. Evaluations return BSDF * |cos(theta_l)|.

import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/material.slang";
__exported import "common/microfacet.slang";
import "common/sampling.slang";

// Below this perceptual roughness a lobe is a mirror (docs/rendering.md §3.1, §4.3): DI shades
// only the diffuse lobe and spec_trace owns the mirror reflection, and a transmissive dielectric
// interface is an exact delta (BsdfLobes.deltaDielectric). Material evaluation floors roughness at
// 0.03, so this classifies everything at the floor (authored r <= 0.03) as a mirror. The GGX lobe
// there (alpha ~ 1e-3) is too narrow for f32 sampling: 1 - (n.h)^2 is quantized as coarsely as
// alpha^2, so f / pdf of a VNDF sample can be off by several times.
static const float kMirrorRoughness = 0.035;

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

// Directional albedo of a white Charlie sheen layer.
float sheenLut(float* luts, float nv, float roughness)
{
    float x = lutCoord(nv);
    float y = lutRoughnessCoord(roughness);
    uint x0 = uint(x);
    uint y0 = uint(y);
    uint x1 = min(x0 + 1, kBsdfLutSize - 1);
    uint y1 = min(y0 + 1, kBsdfLutSize - 1);
    float fx = x - float(x0);
    float fy = y - float(y0);
    float v00 = luts[kBsdfLutSheenOffset + y0 * kBsdfLutSize + x0];
    float v10 = luts[kBsdfLutSheenOffset + y0 * kBsdfLutSize + x1];
    float v01 = luts[kBsdfLutSheenOffset + y1 * kBsdfLutSize + x0];
    float v11 = luts[kBsdfLutSheenOffset + y1 * kBsdfLutSize + x1];
    return lerp(lerp(v00, v10, fx), lerp(v01, v11, fx), fy);
}

// ---- Material decomposition ----

// The compensation LUTs are isotropic. An anisotropic lobe loses about as much energy to multiple
// scattering as the isotropic lobe whose alpha is the power-1.75 mean of its two alphas: fitted to
// the white-conductor furnace, where the geometric mean understates the loss of the wide axis
// and the RMS overstates it (docs/rendering.md §3.1).
float anisotropicLutRoughness(float alphaT, float alphaB)
{
    float alpha = pow(0.5 * (pow(alphaT, 1.75) + pow(alphaB, 1.75)), 1.0 / 1.75);
    return sqrt(alpha);
}

// Lobe weights and Fresnel parameters of one shading point seen from `v` (docs/rendering.md §3.1).
// The layers stack as KHR_materials_clearcoat and _sheen specify them: coat over sheen over the
// base, each layer above scaling the ones below by one minus its directional albedo.
struct BsdfLobes
{
    float alpha;        // Base GGX roughness (isotropic part).
    float roughness;    // Base perceptual roughness.
    bool anisotropic;
    float alphaT;       // Base GGX roughness along `tangent` (anisotropy) and `bitangent`.
    float alphaB;
    float3 tangent;
    float3 bitangent;
    float3 f0;          // Reflection lobe of the opaque part (metal + opaque dielectric).
    float3 f90;
    float3 compensation; // Turquin factor 1 + F0 (1 / E_ss - 1).
    float3 diffuse;      // Lambert albedo, already scaled by (1 - E_spec) of the dielectric.
    float3 diffuseTransmission; // Albedo of the thin-walled back Lambert lobe, scaled like `diffuse`.
    float opaque;        // Weight of the GGX reflection lobe's Fresnel (metal + opaque dielectric).
    float dielectric;    // Weight of the transmissive dielectric interface: (1 - metallic) * transmission.
    // The interface is mirror-smooth (below kMirrorRoughness): sampleBsdf reflects or refracts it
    // about `n` exactly, and evaluateLobes and lobesPdf leave it out, as for any delta lobe.
    bool deltaDielectric;
    float eta;           // n_transmitted / n_incident at this interface.
    float transmissionAlbedo; // E_t of the interface seen from v; 1 for a delta interface.
    float3 tint;         // Base color applied to transmitted light.
    float iridescence;   // Film weight on the opaque reflection lobe's Fresnel.
    float iridescenceIor;
    float iridescenceThickness;
    float coat;          // Clearcoat weight; 0 disables every coat term.
    float coatAlpha;
    float coatRoughness;
    float3 coatNormal;
    float coatCompensation;  // Turquin factor of the coat's F0 = 0.04 GGX lobe.
    float coatAttenuation;   // 1 - coat * E_coat(n_c·v): what the coat lets through to the layers below.
    float3 sheenColor;
    float sheenAlpha;
    float sheenRoughness;
    float sheenMax;      // max3(sheenColor), for the albedo scaling of the base.
    float sheenView;     // 1 - sheenMax * E_sheen(n·v).
    float* luts;         // For the directional albedos of the lobes.
    float probDiffuse;
    float probReflect;
    float probDielectric;
    float probCoat;
    float probSheen;
    float probDiffuseTransmission;
    // Real-time lobe routing (docs/rendering.md §4.3, §5.3): evaluateLobes scales the base GGX, coat
    // and sheen terms by these. The pdfs ignore them. 1 everywhere except where a pass masks them.
    float baseSpecularOn;
    float coatOn;
    float sheenOn;
};

// `inside` is true when `v` lies inside the transmissive volume (the ray hit a back face).
BsdfLobes decompose(float* luts, MaterialSample m, float3 v, bool inside)
{
    float nv = dot(m.normal, v);
    BsdfLobes b;
    b.luts = luts;
    b.alpha = m.roughness * m.roughness;
    b.roughness = m.roughness;
    float3 n = m.normal;
    b.anisotropic = m.anisotropy > 0.0;
    float3 t = m.anisotropyDirection - n * dot(m.anisotropyDirection, n);
    if (b.anisotropic && dot(t, t) > 1e-12)
    {
        b.tangent = normalize(t);
        b.bitangent = cross(n, b.tangent);
    }
    else
    {
        b.anisotropic = false;
        basis(n, b.tangent, b.bitangent);
    }
    // KHR_materials_anisotropy: the tangent axis widens towards alpha 1.
    b.alphaT = b.anisotropic ? lerp(b.alpha, 1.0, m.anisotropy * m.anisotropy) : b.alpha;
    b.alphaB = b.alpha;
    float lutRoughnessValue = b.anisotropic ? anisotropicLutRoughness(b.alphaT, b.alphaB) : m.roughness;

    float transmission = m.transmission * (1.0 - m.metallic);
    float f0Ior = pow((m.ior - 1.0) / (m.ior + 1.0), 2.0);
    float3 f0Dielectric = min(f0Ior * m.specularColor, float3(1.0)) * m.specular;
    float3 f90Dielectric = float3(m.specular);
    float2 ab = dfgLut(luts, nv, lutRoughnessValue);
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
    float3 dielectricDiffuse = opaqueDielectric * saturate(1.0 - eSpecDielectric);
    b.diffuse = dielectricDiffuse * m.baseColor * (1.0 - m.diffuseTransmission);
    b.diffuseTransmission = dielectricDiffuse * m.diffuseTransmissionColor * m.diffuseTransmission;
    b.dielectric = transmission;
    b.deltaDielectric = transmission > 0.0 && baseRoughness(b) < kMirrorRoughness;
    b.eta = inside ? 1.0 / m.ior : m.ior;
    b.transmissionAlbedo = transmission > 0.0 && !b.deltaDielectric
                               ? transmissionLut(luts, nv, m.roughness, m.ior, inside)
                               : 1.0;
    b.tint = m.baseColor;
    b.iridescence = m.iridescence;
    b.iridescenceIor = m.iridescenceIor;
    b.iridescenceThickness = m.iridescenceThickness;

    b.coat = m.clearcoat;
    b.coatRoughness = m.clearcoatRoughness;
    b.coatAlpha = m.clearcoatRoughness * m.clearcoatRoughness;
    b.coatNormal = m.clearcoatNormal;
    b.coatCompensation = 1.0;
    b.coatAttenuation = 1.0;
    float coatAlbedo = 0.0;
    if (b.coat > 0.0)
    {
        // KHR_materials_clearcoat: F0 0.04 (IOR 1.5), F90 1, energy-compensated like the base.
        float2 coatAb = dfgLut(luts, max(dot(b.coatNormal, v), kBsdfMinCos), b.coatRoughness);
        b.coatCompensation = 1.0 + 0.04 * (1.0 / max(coatAb.x + coatAb.y, 1e-3) - 1.0);
        coatAlbedo = b.coat * (coatAb.x * 0.04 + coatAb.y) * b.coatCompensation;
        b.coatAttenuation = saturate(1.0 - coatAlbedo);
    }
    b.sheenColor = m.sheenColor;
    b.sheenRoughness = m.sheenRoughness;
    b.sheenAlpha = m.sheenRoughness * m.sheenRoughness;
    b.sheenMax = max(max(m.sheenColor.r, m.sheenColor.g), m.sheenColor.b);
    float sheenAlbedo = b.sheenMax > 0.0 ? sheenLut(luts, nv, m.sheenRoughness) : 0.0;
    b.sheenView = 1.0 - b.sheenMax * sheenAlbedo;
    b.baseSpecularOn = 1.0;
    b.coatOn = 1.0;
    b.sheenOn = 1.0;

    float inner = b.coatAttenuation * b.sheenView;
    float3 eReflect = opaque * (ab.x * b.f0 + ab.y * b.f90) * b.compensation;
    float wDiffuse = inner * luminance(b.diffuse);
    float wReflect = inner * luminance(eReflect);
    float wDielectric = inner * transmission;
    float wTransmission = inner * luminance(b.diffuseTransmission);
    float wCoat = coatAlbedo;
    float wSheen = b.coatAttenuation * luminance(m.sheenColor) * sheenAlbedo;
    float total = wDiffuse + wReflect + wDielectric + wTransmission + wCoat + wSheen;
    b.probCoat = 0.0;
    b.probSheen = 0.0;
    b.probDiffuseTransmission = 0.0;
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
    b.probCoat = wCoat / total;
    b.probSheen = wSheen / total;
    b.probDiffuseTransmission = wTransmission / total;
    return b;
}

float3 toLocal(float3 d, float3 t, float3 bt, float3 n)
{
    return float3(dot(d, t), dot(d, bt), dot(d, n));
}

// ---- Base GGX terms, anisotropic when the material is (Heitz 2014) ----

float baseD(BsdfLobes b, float3 n, float3 h)
{
    float nh = dot(n, h);
    if (!b.anisotropic)
    {
        return ggxD(saturate(nh), b.alpha * b.alpha);
    }
    if (nh <= 0.0)
    {
        return 0.0;
    }
    float ht = dot(h, b.tangent) / b.alphaT;
    float hb = dot(h, b.bitangent) / b.alphaB;
    float d = ht * ht + hb * hb + nh * nh;
    return 1.0 / (kPi * b.alphaT * b.alphaB * d * d);
}

float baseLambda(BsdfLobes b, float3 n, float3 w)
{
    float wn = dot(n, w);
    if (!b.anisotropic)
    {
        return smithLambda(wn, b.alpha * b.alpha);
    }
    float wt = dot(w, b.tangent) * b.alphaT;
    float wb = dot(w, b.bitangent) * b.alphaB;
    float c2 = max(wn * wn, kBsdfMinCos);
    return 0.5 * (-1.0 + sqrt(1.0 + (wt * wt + wb * wb) / c2));
}

float baseG1(BsdfLobes b, float3 n, float3 w)
{
    return 1.0 / (1.0 + baseLambda(b, n, w));
}

float baseG2(BsdfLobes b, float3 n, float3 v, float3 l)
{
    return 1.0 / (1.0 + baseLambda(b, n, v) + baseLambda(b, n, l));
}

// A visible normal of the base lobe seen from `v`, in world space.
float3 sampleBaseNormal(BsdfLobes b, float3 n, float3 v, float2 u)
{
    float3 hLocal = sampleVndf(toLocal(v, b.tangent, b.bitangent, n), float2(b.alphaT, b.alphaB), u);
    return b.tangent * hLocal.x + b.bitangent * hLocal.y + n * hLocal.z;
}

// Fresnel of the opaque reflection lobe at cos(theta_h) = vh, iridescent where the film is.
float3 opaqueFresnel(BsdfLobes b, float vh)
{
    float3 f = schlick(b.f0, b.f90, vh);
    if (b.iridescence > 0.0)
    {
        f = lerp(f, iridescenceFresnel(vh, b.iridescenceIor, b.iridescenceThickness, b.f0), b.iridescence);
    }
    return f;
}

// BSDF * |cos(theta_l)| for `l` on the reflection side, split for demodulation (Charter §10.4).
// Light from the back hemisphere reaches only the thin-walled diffuse transmission lobe, which is
// returned as diffuse.
struct BsdfValue
{
    float3 diffuse;
    float3 specular;
};

// The microfacet normal that refracts `v` into `l` across the interface (Walter 2007's generalized
// half vector), on `n`'s side. False for back-facing microfacets, and at an index-matched
// interface (eta 1) where straight transmission leaves no half vector.
bool refractionHalfVector(BsdfLobes b, float3 n, float3 v, float3 l, out float3 h)
{
    float3 sum = v + b.eta * l;
    h = n;
    if (dot(sum, sum) <= 1e-12)
    {
        return false;
    }
    h = -normalize(sum);
    if (dot(h, n) < 0.0)
    {
        h = -h;
    }
    return dot(v, h) > 0.0 && dot(l, h) < 0.0;
}

// Jacobian of the refracted direction with respect to the half vector, |dω_h / dω_l|.
float refractionJacobian(float eta, float vh, float lh)
{
    float denom = vh + eta * lh;
    return eta * eta * abs(lh) / (denom * denom);
}

// evaluateBsdf with the lobes of (m, v) already decomposed, for callers that evaluate many `l`.
BsdfValue evaluateLobes(BsdfLobes b, float3 n, float3 v, float3 l)
{
    BsdfValue r;
    r.diffuse = float3(0.0);
    r.specular = float3(0.0);
    float nv = dot(n, v);
    float nl = dot(n, l);
    if (nv <= kBsdfMinCos)
    {
        return r;
    }
    if (nl <= kBsdfMinCos)
    {
        if (nl >= -kBsdfMinCos)
        {
            return r;
        }
        float layered = b.coatAttenuation * b.sheenView;
        if (any(b.diffuseTransmission > 0.0))
        {
            r.diffuse = b.diffuseTransmission * (layered * -nl / kPi);
        }
        float3 h;
        if (b.dielectric > 0.0 && !b.deltaDielectric && refractionHalfVector(b, n, v, l, h))
        {
            // Rough refraction (Walter 2007), normalized like sampleBsdf's refraction weight:
            // dielectric (1 - F) / E_t * tint * D G2 (v·h) J / (n·v), J = |dω_h / dω_l|, which
            // already holds the |n·l| of the rendering equation.
            float vh = dot(v, h);
            float lh = dot(l, h);
            float t = b.dielectric * (1.0 - fresnelDielectric(vh, b.eta)) / b.transmissionAlbedo *
                      baseD(b, n, h) * baseG2(b, n, v, l) * vh * refractionJacobian(b.eta, vh, lh) / nv;
            r.specular = b.tint * (t * layered * b.baseSpecularOn);
        }
        return r;
    }
    float3 h = normalize(v + l);
    float vh = saturate(dot(v, h));
    float dg = baseD(b, n, h) * baseG2(b, n, v, l) / (4.0 * nv * nl);
    float3 fresnel = b.opaque * opaqueFresnel(b, vh) * b.compensation;
    float dielectricReflect =
        b.deltaDielectric ? 0.0 : b.dielectric * fresnelDielectric(vh, b.eta) / b.transmissionAlbedo;
    float layered = b.coatAttenuation * b.sheenView;
    r.specular = (fresnel + dielectricReflect) * (dg * nl * layered * b.baseSpecularOn);
    r.diffuse = b.diffuse * (nl * layered / kPi);
    if (b.sheenMax > 0.0)
    {
        float sheen = charlieLobe(nv, nl, saturate(dot(n, h)), b.sheenAlpha);
        r.specular += b.sheenColor * (sheen * b.coatAttenuation * b.sheenOn);
    }
    if (b.coat > 0.0)
    {
        float3 nc = b.coatNormal;
        float cv = dot(nc, v);
        float cl = dot(nc, l);
        if (cv > kBsdfMinCos && cl > kBsdfMinCos)
        {
            float a2 = b.coatAlpha * b.coatAlpha;
            float coat = ggxD(saturate(dot(nc, h)), a2) * smithG2(cv, cl, a2) / (4.0 * cv) *
                         schlick(float3(0.04), float3(1.0), vh).x * b.coatCompensation;
            r.specular += float3(b.coat * coat * b.coatOn);
        }
    }
    return r;
}

BsdfValue evaluateBsdf(float* luts, MaterialSample m, float3 v, float3 l, bool inside)
{
    return evaluateLobes(decompose(luts, m, v, inside), m.normal, v, l);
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
    float g1 = baseG1(b, n, v);
    float pdf = 0.0;
    if (nl > 0.0)
    {
        float3 h = normalize(v + l);
        float vh = saturate(dot(v, h));
        float reflectPdf = g1 * baseD(b, n, h) / (4.0 * nv);
        pdf += b.probDiffuse * nl / kPi;
        pdf += b.probSheen * nl / kPi;
        pdf += b.probReflect * reflectPdf;
        if (!b.deltaDielectric)
        {
            pdf += b.probDielectric * fresnelDielectric(vh, b.eta) * reflectPdf;
        }
        if (b.probCoat > 0.0)
        {
            pdf += b.probCoat * coatReflectionPdf(b, v, l);
        }
        return pdf;
    }
    pdf = b.probDiffuseTransmission * -nl / kPi;
    if (b.probDielectric <= 0.0 || b.deltaDielectric)
    {
        return pdf;
    }
    float3 h;
    if (!refractionHalfVector(b, n, v, l, h))
    {
        return pdf;
    }
    float vh = dot(v, h);
    float hPdf = g1 * vh * baseD(b, n, h) / nv;
    return pdf + b.probDielectric * (1.0 - fresnelDielectric(vh, b.eta)) * hPdf *
                     refractionJacobian(b.eta, vh, dot(l, h));
}

// Solid-angle pdf with which sampleBsdf produces `l` (any side), for MIS.
float bsdfPdf(float* luts, MaterialSample m, float3 v, float3 l, bool inside)
{
    return lobesPdf(decompose(luts, m, v, inside), m.normal, v, l);
}

struct BsdfSample
{
    float3 direction;
    float3 weight; // BSDF * |cos| / pdf.
    float pdf;     // Mixture pdf, for MIS; for a delta lobe its discrete probability.
    bool delta;    // From the delta dielectric interface: no NEE can produce it (MIS weight 1).
    bool transmitted;        // Refracted into (or out of) the dielectric's volume.
    bool diffuseTransmitted; // Left through the thin-walled back side; no medium change.
};

// One-sample MIS over the lobes. `u.x` picks the lobe, `u.yz` sample it. Returns pdf 0 when the
// sample is invalid. Lobe order on u.x: diffuse, reflection, dielectric, coat, sheen, diffuse
// transmission.
BsdfSample sampleBsdf(float* luts, MaterialSample m, float3 v, float3 u, bool inside)
{
    BsdfSample s;
    s.direction = float3(0.0);
    s.weight = float3(0.0);
    s.pdf = 0.0;
    s.delta = false;
    s.transmitted = false;
    s.diffuseTransmitted = false;
    float3 n = m.normal;
    float nv = dot(n, v);
    if (nv <= kBsdfMinCos)
    {
        return s;
    }
    BsdfLobes b = decompose(luts, m, v, inside);
    float dielectricEnd = b.probDiffuse + b.probReflect + b.probDielectric;
    float coatEnd = dielectricEnd + b.probCoat;
    float sheenEnd = coatEnd + b.probSheen;

    if (u.x < b.probDiffuse)
    {
        s.direction = sampleCosineHemisphere(n, u.yz);
    }
    else if (u.x >= b.probDiffuse + b.probReflect && u.x < dielectricEnd && b.deltaDielectric)
    {
        // A mirror-smooth interface reflects or refracts about n exactly, picked by Fresnel with
        // the lobe pick's u.x: the limit of the rough branch below (G2 / G1 = 1, E_t = 1).
        float pick = (u.x - b.probDiffuse - b.probReflect) / max(b.probDielectric, 1e-6);
        float fresnel = fresnelDielectric(nv, b.eta);
        float weight = b.dielectric * b.coatAttenuation * b.sheenView / b.probDielectric;
        s.delta = true;
        if (pick < fresnel)
        {
            s.direction = reflect(-v, n);
            s.pdf = b.probDielectric * fresnel;
            s.weight = float3(weight);
            return s;
        }
        s.direction = refract(-v, n, 1.0 / b.eta);
        s.transmitted = true;
        s.pdf = b.probDielectric * (1.0 - fresnel);
        s.weight = b.tint * weight;
        return s;
    }
    else if (u.x < dielectricEnd)
    {
        float3 h = sampleBaseNormal(b, n, v, u.yz);
        float vh = dot(v, h);
        if (vh <= 0.0)
        {
            return s;
        }
        if (u.x >= b.probDiffuse + b.probReflect)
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
                // Only the dielectric lobe refracts: its weight is G2 / G1 / E_t over the lobe pick,
                // under the coat and sheen above it.
                s.direction = l;
                s.transmitted = true;
                // An index-matched interface passes l = -v for every h: a delta lobe NEE cannot
                // reach, so a huge pdf gives the BSDF hit full MIS weight (and stays finite squared).
                s.pdf = abs(b.eta - 1.0) < 1e-4 ? 1e15 : lobesPdf(b, n, v, l);
                float g = baseG2(b, n, v, l) / baseG1(b, n, v);
                float layered = b.coatAttenuation * b.sheenView;
                s.weight = b.tint * (b.dielectric * g * layered / (b.transmissionAlbedo * b.probDielectric));
                return s;
            }
        }
        s.direction = reflect(-v, h);
    }
    else if (u.x < coatEnd)
    {
        s.direction = sampleCoatDirection(b, v, u.yz);
    }
    else if (u.x < sheenEnd)
    {
        s.direction = sampleCosineHemisphere(n, u.yz);
    }
    else
    {
        // Thin-walled diffuse transmission: its own estimator over the lobe pick, like refraction.
        float3 l = sampleCosineHemisphere(-n, u.yz);
        float nl = dot(n, l);
        if (nl >= -kBsdfMinCos || b.probDiffuseTransmission <= 0.0)
        {
            return s;
        }
        s.direction = l;
        s.diffuseTransmitted = true;
        s.pdf = lobesPdf(b, n, v, l);
        s.weight = b.diffuseTransmission * (b.coatAttenuation * b.sheenView / b.probDiffuseTransmission);
        return s;
    }
    float nl = dot(n, s.direction);
    if (nl <= kBsdfMinCos)
    {
        return s;
    }
    s.pdf = lobesPdf(b, n, v, s.direction);
    if (s.pdf <= 0.0)
    {
        return s;
    }
    BsdfValue f = evaluateLobes(b, n, v, s.direction);
    s.weight = (f.diffuse + f.specular) / s.pdf;
    return s;
}

// ---- Directional albedos (Charter §10.4 demodulation, real-time lobe selection) ----

// Of the base GGX reflection lobe under the coat and sheen: the opaque part's Fresnel and the
// transmissive dielectric's reflection, which share its microfacets. Iridescence is taken at n·v.
float3 baseSpecularAlbedo(BsdfLobes b, float nv)
{
    float roughness = b.anisotropic ? anisotropicLutRoughness(b.alphaT, b.alphaB) : b.roughness;
    float2 ab = dfgLut(b.luts, nv, roughness);
    float3 f0 = b.f0;
    if (b.iridescence > 0.0)
    {
        f0 = lerp(f0, iridescenceFresnel(saturate(nv), b.iridescenceIor, b.iridescenceThickness, b.f0), b.iridescence);
    }
    float3 albedo = b.opaque * (ab.x * f0 + ab.y * b.f90) * b.compensation;
    if (b.deltaDielectric)
    {
        // Exactly what the mirror reflection of sampleBsdf's delta branch carries.
        albedo += b.dielectric * fresnelDielectric(saturate(nv), b.eta);
    }
    else if (b.dielectric > 0.0)
    {
        // Schlick's average of the interface's Fresnel, over E_t like dielectricReflect in evaluateLobes.
        float dielectricF0 = iorToF0(b.eta, 1.0);
        albedo += b.dielectric * (ab.x * dielectricF0 + ab.y) / b.transmissionAlbedo;
    }
    return albedo * (b.coatAttenuation * b.sheenView);
}

// The refracted direction of one visible-normal sample of the dielectric lobe, and its weight:
// the expected value over the Fresnel choice between reflection and refraction, dielectric *
// (1 - F) * tint * G2 / G1 under the coat and sheen, over E_t (sampleBsdf's refraction without
// the lobe pick). False on total internal reflection or a direction on the wrong side.
bool sampleRefraction(BsdfLobes b, float3 n, float3 v, float2 u, out float3 l, out float3 weight)
{
    l = -v;
    weight = float3(0.0);
    if (b.dielectric <= 0.0 || dot(n, v) <= kBsdfMinCos)
    {
        return false;
    }
    // A delta interface refracts about n itself (G2 / G1 = 1).
    float3 h = b.deltaDielectric ? n : sampleBaseNormal(b, n, v, u);
    float vh = dot(v, h);
    float fresnel = vh > 0.0 ? fresnelDielectric(vh, b.eta) : 1.0;
    if (fresnel >= 1.0)
    {
        return false;
    }
    l = refract(-v, h, 1.0 / b.eta);
    if (dot(n, l) >= -kBsdfMinCos)
    {
        return false;
    }
    float g = b.deltaDielectric ? 1.0 : baseG2(b, n, v, l) / baseG1(b, n, v);
    weight = b.tint * (b.dielectric * (1.0 - fresnel) * g * b.coatAttenuation * b.sheenView / b.transmissionAlbedo);
    return true;
}

float coatAlbedo(BsdfLobes b)
{
    return 1.0 - b.coatAttenuation;
}

float3 sheenAlbedo(BsdfLobes b, float nv)
{
    return b.sheenMax > 0.0 ? b.sheenColor * (sheenLut(b.luts, nv, b.sheenRoughness) * b.coatAttenuation) : float3(0.0);
}

// Diffuse reflection plus diffuse transmission, under the coat and sheen.
float3 diffuseAlbedo(BsdfLobes b)
{
    return (b.diffuse + b.diffuseTransmission) * (b.coatAttenuation * b.sheenView);
}

// The specular and diffuse directional albedos the denoiser demodulates by (Charter §10.4).
float3 specularAlbedo(BsdfLobes b, float nv)
{
    return baseSpecularAlbedo(b, nv) + coatAlbedo(b) + sheenAlbedo(b, nv);
}

float3 specularAlbedo(float* luts, MaterialSample m, float3 v)
{
    BsdfLobes b = decompose(luts, m, v, false);
    return specularAlbedo(b, dot(m.normal, v));
}

// Perceptual roughness of the base GGX lobe for routing: the mean of an anisotropic lobe.
float baseRoughness(BsdfLobes b)
{
    return b.anisotropic ? sqrt(sqrt(b.alphaT * b.alphaB)) : b.roughness;
}

// `b` with the base GGX and coat terms on only where their perceptual roughness lies in
// [minRoughness, maxRoughness), and the sheen on when `sheen` (docs/rendering.md §4.3, §5.3).
BsdfLobes routeSpecular(BsdfLobes b, float minRoughness, float maxRoughness, bool sheen)
{
    float base = baseRoughness(b);
    b.baseSpecularOn = base >= minRoughness && base < maxRoughness ? 1.0 : 0.0;
    b.coatOn = b.coat > 0.0 && b.coatRoughness >= minRoughness && b.coatRoughness < maxRoughness ? 1.0 : 0.0;
    b.sheenOn = sheen ? 1.0 : 0.0;
    return b;
}

// Whether any light reaches `b` from behind its geometric surface: only diffuse transmission does.
bool transmitsDiffuse(BsdfLobes b)
{
    return any(b.diffuseTransmission > 0.0);
}

// Solid-angle pdf of a visible-normal sample of the base GGX lobe that reflects `v` into `l`.
float baseReflectionPdf(BsdfLobes b, float3 n, float3 v, float3 l)
{
    float nv = dot(n, v);
    if (nv <= kBsdfMinCos || dot(n, l) <= kBsdfMinCos)
    {
        return 0.0;
    }
    return baseG1(b, n, v) * baseD(b, n, normalize(v + l)) / (4.0 * nv);
}

// The same for the coat lobe.
float coatReflectionPdf(BsdfLobes b, float3 v, float3 l)
{
    float3 nc = b.coatNormal;
    float cv = dot(nc, v);
    if (b.coat <= 0.0 || cv <= kBsdfMinCos || dot(nc, l) <= kBsdfMinCos)
    {
        return 0.0;
    }
    float a2 = b.coatAlpha * b.coatAlpha;
    return smithG1(cv, a2) * ggxD(saturate(dot(nc, normalize(v + l))), a2) / (4.0 * cv);
}

// A coat reflection of `v` about a visible coat normal.
float3 sampleCoatDirection(BsdfLobes b, float3 v, float2 u)
{
    float3 nc = b.coatNormal;
    float3 t;
    float3 bt;
    basis(nc, t, bt);
    float3 hLocal = sampleVndf(toLocal(v, t, bt, nc), b.coatAlpha, u);
    return reflect(-v, t * hLocal.x + bt * hLocal.y + nc * hLocal.z);
}
