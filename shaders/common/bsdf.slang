// SPDX-License-Identifier: Apache-2.0
// Shared BSDF of every shading path (docs/rendering.md §3.1): Lambert diffuse plus GGX specular
// (height-correlated Smith G2, spherical-cap VNDF sampling) with KHR_materials_specular F0/F90
// and Turquin 2019 energy compensation, and a rough dielectric interface for transmission
// (Walter 2007, exact Fresnel and total internal reflection) compensated by its directional
// albedo E_t, under the layered lobes of §3.1 (clearcoat, sheen, anisotropy, iridescence and
// thin-walled diffuse transmission). This module re-exports the microfacet terms
// (common/microfacet.slang), the lobe decomposition (common/bsdf_lobes.slang) and the LUT lookups
// (common/bsdf_lut.slang). The compensation LUTs are written once by bsdf_luts.slang from this
// same code.
//
// Conventions: `v` points from the surface to the viewer, `l` towards the light; directions are
// world space and the shading normal faces `v`. Evaluations return BSDF * |cos(theta_l)|.

import "kagami/shader_lib/scene.slang";
__exported import "common/bsdf_lobes.slang";
__exported import "common/bsdf_lut.slang";
import "common/color.slang";
import "common/material.slang";
__exported import "common/microfacet.slang";
import "common/sampling.slang";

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

// The specular and diffuse directional albedos the network's input is demodulated by (Charter §10.4).
float3 specularAlbedo(BsdfLobes b, float nv)
{
    return baseSpecularAlbedo(b, nv) + coatAlbedo(b) + sheenAlbedo(b, nv);
}

float3 specularAlbedo(float* luts, MaterialSample m, float3 v)
{
    BsdfLobes b = decompose(luts, m, v, false);
    return specularAlbedo(b, dot(m.normal, v));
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

// Whether spec_trace lights the base GGX lobe of `b` (docs/rendering.md §5.3).
bool tracesBase(BsdfLobes b)
{
    return baseRoughness(b) < kSpecTraceMaxRoughness || luminance(b.f0) > kSpecTraceReflectance;
}

// The lobes of `b` that gi_trace lights: all but those.
BsdfLobes lobesOfGi(BsdfLobes b)
{
    BsdfLobes rest = routeSpecular(b, kSpecTraceMaxRoughness, 2.0, true);
    rest.baseSpecularOn = tracesBase(b) ? 0.0 : 1.0;
    return rest;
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

// ---- The specular-lobe mixture of continuation rays (path.slang sampleSpecularLobe) ----

// `lobes` with near-mirror lobes widened to alpha 2e-3, where the pdf is still finite.
BsdfLobes widenedSpecular(BsdfLobes lobes)
{
    BsdfLobes b = lobes;
    b.alpha = max(b.alpha, 2e-3);
    b.alphaT = max(b.alphaT, 2e-3);
    b.alphaB = max(b.alphaB, 2e-3);
    b.coatAlpha = max(b.coatAlpha, 2e-3);
    return b;
}

// Pick probabilities of the switched-on base GGX, coat and sheen lobes of widened `b`, each in
// proportion to its albedo; all zero when none reflects.
float3 specularLobePicks(BsdfLobes b, float nv)
{
    float3 w = float3(b.baseSpecularOn * luminance(baseSpecularAlbedo(b, nv)),
                      b.coat > 0.0 ? b.coatOn * coatAlbedo(b) : 0.0, b.sheenOn * luminance(sheenAlbedo(b, nv)));
    float total = w.x + w.y + w.z;
    return total > 0.0 ? w / total : float3(0.0);
}

// Solid-angle pdf of `l` under the mixture: picks (base, coat, sheen) as specularLobePicks.
float specularLobePdf(BsdfLobes b, float3 picks, float3 n, float3 v, float3 l)
{
    return picks.x * baseReflectionPdf(b, n, v, l) + picks.y * coatReflectionPdf(b, v, l) +
           picks.z * max(dot(n, l), 0.0) / kPi;
}
