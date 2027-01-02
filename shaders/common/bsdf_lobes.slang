// SPDX-License-Identifier: Apache-2.0
// Lobe decomposition of a shading point (docs/rendering.md §3.1): the layer weights, Fresnel
// parameters and lobe-selection probabilities that common/bsdf.slang evaluates and samples.
// Re-exported by common/bsdf.slang.

import "kagami/shader_lib/scene.slang";
import "common/bsdf_lut.slang";
import "common/color.slang";
import "common/material.slang";
import "common/microfacet.slang";
import "common/sampling.slang";

// Below this perceptual roughness a lobe is a mirror (docs/rendering.md §3.1, §4.3): DI shades
// only the diffuse lobe and spec_trace owns the mirror reflection, and a transmissive dielectric
// interface is an exact delta (BsdfLobes.deltaDielectric). Material evaluation floors roughness at
// 0.03, so this classifies everything at the floor (authored r <= 0.03) as a mirror. The GGX lobe
// there (alpha ~ 1e-3) is too narrow for f32 sampling: 1 - (n.h)^2 is quantized as coarsely as
// alpha^2, so f / pdf of a VNDF sample can be off by several times.
static const float kMirrorRoughness = 0.035;
// Below this perceptual roughness the sky reflected by a glossy lobe comes from spec_trace's BSDF
// sample, not from DI (docs/rendering.md §4.3): a sky sample drawn by its own radiance rarely falls
// inside a narrow lobe, so DI's estimate of that reflection is high-variance. Must not exceed
// kSpecTraceMaxRoughness, or the lobes between the two would lose their sky reflection.
static const float kSkyGlossyRoughness = 0.3;
// §5.3: the specular lobe of rougher pixels comes from the GI sample; smoother ones trace their own.
// Rough hits on secondary paths likewise take their specular light from the cache.
static const float kSpecTraceMaxRoughness = 0.3;
// But a surface that reflects more than this head on, a metal, has hardly any other light: always its own rays.
static const float kSpecTraceReflectance = 0.2;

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
    b.diffuse = m.diffuseLobeOff ? float3(0.0) : dielectricDiffuse * m.baseColor * (1.0 - m.diffuseTransmission);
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

// Perceptual roughness of the base GGX lobe for routing: the mean of an anisotropic lobe.
float baseRoughness(BsdfLobes b)
{
    return b.anisotropic ? sqrt(sqrt(b.alphaT * b.alphaB)) : b.roughness;
}
