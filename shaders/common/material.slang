// SPDX-License-Identifier: Apache-2.0
// glTF metallic-roughness material evaluation (Charter §10.3, §11.1). Color textures and factors
// are Rec.709; the product is converted to the Rec.2020 working space after sampling.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/sampling.slang";
import "common/waves.slang";

// Overridden at link time by base.slang. All other consumers keep the complete material model.
extern static const bool kExtendedMaterials = true;

struct MaterialSample
{
    float3 baseColor; // Linear Rec.2020.
    float alpha;      // Base-color alpha (coverage for kAlphaModeMask and kAlphaModeBlend).
    float metallic;
    float roughness;  // Perceptual roughness.
    float specular;   // KHR_materials_specular specularFactor: dielectric F0 scale and F90.
    float3 specularColor; // KHR_materials_specular specularColorFactor, linear Rec.2020.
    float ior;
    float transmission;   // KHR_materials_transmission; 0 for opaque materials.
    float thickness;      // KHR_materials_volume; 0 is thin-walled.
    float3 attenuationColor;   // Linear Rec.2020.
    float attenuationDistance; // Meters; 0 encodes +infinity.
    float3 emission;  // Linear Rec.2020 nits.
    float3 normal;    // Shading normal after normal mapping, same hemisphere as the geometry.
    // Extended lobes (docs/rendering.md §3.1); each is off at its default.
    float clearcoat;          // KHR_materials_clearcoat layer weight; 0 disables the coat.
    float clearcoatRoughness; // Perceptual.
    float3 clearcoatNormal;   // Coat shading normal, same hemisphere as the geometry.
    float3 sheenColor;        // KHR_materials_sheen, linear Rec.2020; black disables the sheen.
    float sheenRoughness;     // Perceptual.
    float anisotropy;         // KHR_materials_anisotropy strength in [0, 1].
    float3 anisotropyDirection; // World-space unit tangent of the stretched GGX axis, normal to `normal`.
    float iridescence;        // KHR_materials_iridescence weight; 0 disables the film.
    float iridescenceIor;
    float iridescenceThickness; // Nanometers.
    float diffuseTransmission;  // KHR_materials_diffuse_transmission weight (thin-walled).
    float3 diffuseTransmissionColor; // Linear Rec.2020.
    float dispersion;        // KHR_materials_dispersion 20 / V_d; 0: none (§9.2).
    float3 subsurfaceRadius; // Burley mean free path in meters, Rec.2020 channels; 0: no SSS (§14).
    bool diffuseLobeOff;     // Leaves out the Lambert reflection lobe, which SSS replaces (§14).
    float waveTurn;          // RMS turn of `normal` by moving waves since the previous frame, radians.
};

// glTF defaults for the KHR material extensions a MaterialRecord without kMaterialExtension omits.
void setExtensionDefaults(inout MaterialSample m)
{
    m.specularColor = float3(1.0);
    m.ior = 1.5;
    m.transmission = 0.0;
    m.thickness = 0.0;
    m.attenuationColor = float3(1.0);
    m.attenuationDistance = 0.0;
    m.clearcoat = 0.0;
    m.clearcoatRoughness = 0.0;
    m.clearcoatNormal = float3(0.0, 0.0, 1.0);
    m.sheenColor = float3(0.0);
    m.sheenRoughness = 0.0;
    m.anisotropy = 0.0;
    m.anisotropyDirection = float3(1.0, 0.0, 0.0);
    m.iridescence = 0.0;
    m.iridescenceIor = 1.3;
    m.iridescenceThickness = 0.0;
    m.diffuseTransmission = 0.0;
    m.diffuseTransmissionColor = float3(1.0);
    m.dispersion = 0.0;
    m.subsurfaceRadius = float3(0.0);
    m.diffuseLobeOff = false;
    m.waveTurn = 0.0;
}

// Samples with explicit gradients (VisBuffer pixels) or, when both are zero, at mip `lod`.
float4 sampleTexture(uint texture, uint sampler, Surface s, float lod)
{
    Texture2D<float4> t = gSampledTextures[NonUniformResourceIndex(texture)];
    SamplerState state = gSamplers[NonUniformResourceIndex(sampler)];
    if (any(s.uvDdx != 0.0) || any(s.uvDdy != 0.0))
    {
        return t.SampleGrad(state, s.uv, s.uvDdx, s.uvDdy);
    }
    return t.SampleLevel(state, s.uv, lod);
}

// glTF alphaCutoff, stored as unorm16 in MaterialRecord::flags bits 16-31.
float alphaCutoff(MaterialRecord m)
{
    return float(m.flags >> 16) / 65535.0;
}

// Base-color alpha of `m` at `uv`, the coverage of alpha-cutout and alpha-blended materials:
// with explicit gradients (VisBuffer fragments) or, when both are zero, at mip `lod` (ray hits).
float baseColorAlpha(MaterialRecord m, float2 uv, float2 ddx, float2 ddy, float lod)
{
    float alpha = m.baseColorFactor.a;
    if (m.baseColorTexture != 0)
    {
        Texture2D<float4> t = gSampledTextures[NonUniformResourceIndex(m.baseColorTexture)];
        SamplerState state = gSamplers[NonUniformResourceIndex(m.sampler)];
        bool gradients = any(ddx != 0.0) || any(ddy != 0.0);
        alpha *= gradients ? t.SampleGrad(state, uv, ddx, ddy).a : t.SampleLevel(state, uv, lod).a;
    }
    return alpha;
}

// The tangent of `s` made orthogonal to `n`; false when the mesh has no tangents.
bool surfaceTangent(Surface s, float3 n, out float3 tangent, out float3 bitangent)
{
    tangent = float3(1.0, 0.0, 0.0);
    bitangent = float3(0.0, 1.0, 0.0);
    if (dot(s.tangent.xyz, s.tangent.xyz) <= 0.0)
    {
        return false;
    }
    float3 t = s.tangent.xyz - n * dot(s.tangent.xyz, n);
    if (dot(t, t) <= 1e-12)
    {
        return false;
    }
    tangent = normalize(t);
    bitangent = cross(n, tangent) * s.tangent.w;
    return true;
}

// The interpolated normal of `s` perturbed by tangent-space normal map `texture` (0: none), kept on
// the visible side of the geometry.
float3 mappedNormal(Surface s, uint texture, uint sampler, float scale, float lod)
{
    float3 tangent;
    float3 bitangent;
    if (texture == 0 || !surfaceTangent(s, s.normal, tangent, bitangent))
    {
        return s.normal;
    }
    float3 t = sampleTexture(texture, sampler, s, lod).xyz * 2.0 - 1.0;
    t.xy *= scale;
    float3 mapped = normalize(tangent * t.x + bitangent * t.y + s.normal * max(t.z, 1e-4));
    return dot(mapped, s.geometricNormal) > 0.0 ? mapped : s.normal;
}

// Reads the M6 lobes of MaterialExtension `e` (docs/rendering.md §3.1, §3.2) into `m`, whose
// `normal` is already final.
void evaluateExtendedLobes(inout MaterialSample m, MaterialExtension e, Surface s, uint sampler, float lod)
{
    m.clearcoat = e.clearcoat;
    m.clearcoatRoughness = e.clearcoatRoughness;
    m.clearcoatNormal = s.normal;
    if (m.clearcoat > 0.0)
    {
        if (e.clearcoatTexture != 0)
        {
            m.clearcoat *= sampleTexture(e.clearcoatTexture, sampler, s, lod).r;
        }
        if (e.clearcoatRoughnessTexture != 0)
        {
            m.clearcoatRoughness *= sampleTexture(e.clearcoatRoughnessTexture, sampler, s, lod).g;
        }
        m.clearcoatNormal = mappedNormal(s, e.clearcoatNormalTexture, sampler, e.clearcoatNormalScale, lod);
    }
    m.clearcoat = saturate(m.clearcoat);
    m.clearcoatRoughness = clamp(m.clearcoatRoughness, 0.03, 1.0);

    float3 sheen = e.sheenColor;
    float sheenRoughness = e.sheenRoughness;
    if (any(sheen > 0.0))
    {
        if (e.sheenColorTexture != 0)
        {
            sheen *= sampleTexture(e.sheenColorTexture, sampler, s, lod).rgb;
        }
        if (e.sheenRoughnessTexture != 0)
        {
            sheenRoughness *= sampleTexture(e.sheenRoughnessTexture, sampler, s, lod).a;
        }
    }
    m.sheenColor = saturate(rec709ToRec2020(sheen));
    // The Charlie distribution degenerates towards 0; 0.07 is where its fit stays accurate.
    m.sheenRoughness = clamp(sheenRoughness, 0.07, 1.0);

    float2 direction = float2(1.0, 0.0);
    float anisotropy = e.anisotropyStrength;
    if (anisotropy > 0.0 && e.anisotropyTexture != 0)
    {
        float3 a = sampleTexture(e.anisotropyTexture, sampler, s, lod).rgb;
        direction = a.rg * 2.0 - 1.0;
        anisotropy *= a.b;
    }
    float c = cos(e.anisotropyRotation);
    float sn = sin(e.anisotropyRotation);
    direction = float2(c * direction.x - sn * direction.y, sn * direction.x + c * direction.y);
    float3 tangent;
    float3 bitangent;
    if (!surfaceTangent(s, m.normal, tangent, bitangent))
    {
        basis(m.normal, tangent, bitangent);
    }
    float3 world = tangent * direction.x + bitangent * direction.y;
    m.anisotropy = dot(world, world) > 1e-12 ? saturate(anisotropy) : 0.0;
    m.anisotropyDirection = m.anisotropy > 0.0 ? normalize(world) : tangent;

    m.iridescence = e.iridescence;
    m.iridescenceIor = e.iridescenceIor;
    m.iridescenceThickness = e.iridescenceThicknessMax;
    if (m.iridescence > 0.0)
    {
        if (e.iridescenceTexture != 0)
        {
            m.iridescence *= sampleTexture(e.iridescenceTexture, sampler, s, lod).r;
        }
        if (e.iridescenceThicknessTexture != 0)
        {
            float t = sampleTexture(e.iridescenceThicknessTexture, sampler, s, lod).g;
            m.iridescenceThickness = lerp(e.iridescenceThicknessMin, e.iridescenceThicknessMax, t);
        }
    }
    m.iridescence = saturate(m.iridescence);
    m.iridescenceThickness = max(m.iridescenceThickness, 0.0);

    float3 transmissionColor = e.diffuseTransmissionColor;
    float diffuseTransmission = e.diffuseTransmission;
    if (diffuseTransmission > 0.0)
    {
        if (e.diffuseTransmissionTexture != 0)
        {
            diffuseTransmission *= sampleTexture(e.diffuseTransmissionTexture, sampler, s, lod).a;
        }
        if (e.diffuseTransmissionColorTexture != 0)
        {
            transmissionColor *= sampleTexture(e.diffuseTransmissionColorTexture, sampler, s, lod).rgb;
        }
    }
    m.diffuseTransmission = saturate(diffuseTransmission);
    m.diffuseTransmissionColor = saturate(rec709ToRec2020(transmissionColor));
}

// No dispersed channel: the path carries all three.
static const uint kAllChannels = 3;
// Dominant wavelengths of the Rec.2020 primaries, in nanometers.
static const float3 kChannelWavelengths = float3(630.0, 532.0, 467.0);

// The index of refraction of `m` for one Rec.2020 channel (KHR_materials_dispersion): a Cauchy
// fit n = A + B / λ² through n_d at 587.56 nm with n_F − n_C = (n_d − 1) / V_d, where
// V_d = 20 / dispersion. kAllChannels keeps n_d.
float channelIor(MaterialSample m, uint channel)
{
    if (channel == kAllChannels || m.dispersion <= 0.0)
    {
        return m.ior;
    }
    float b = (m.ior - 1.0) * (m.dispersion / 20.0) / (1.0 / (486.13 * 486.13) - 1.0 / (656.27 * 656.27));
    float a = m.ior - b / (587.56 * 587.56);
    float lambda = kChannelWavelengths[channel];
    return a + b / (lambda * lambda);
}

// Beer-Lambert transmittance over `distance` inside the volume of `m` (1 when thin-walled or
// non-absorbing: attenuationDistance 0 encodes +infinity).
float3 volumeTransmittance(MaterialSample m, float distance)
{
    if (m.thickness <= 0.0 || m.attenuationDistance <= 0.0)
    {
        return float3(1.0);
    }
    return pow(m.attenuationColor, float3(distance / m.attenuationDistance));
}

// Decals (docs/rendering.md §14), in list order over the sample: base color, metallic,
// roughness, normal and emission blend towards the decal material by its base-color alpha times
// the angle fade. The decal's uv gradients at a VisBuffer pixel (which has surface uv gradients)
// come from the pixel's footprint on the surface; ray hits use `lod`.
void applyDecals(FrameConstants* frame, Surface s, float lod, inout MaterialSample result)
{
    bool gradients = any(s.uvDdx != 0.0) || any(s.uvDdy != 0.0);
    for (uint i = 0; i < frame.decalCount; ++i)
    {
        DecalRecord d = frame.decals[i];
        float4 p = float4(s.position, 1.0);
        float3 local = float3(dot(d.rows[0], p), dot(d.rows[1], p), dot(d.rows[2], p));
        float3 axis = normalize(d.rows[2].xyz);
        float facing = dot(s.normal, axis);
        if (any(abs(local) > 1.0) || facing <= 0.0)
        {
            continue;
        }
        Surface ds = s;
        ds.uv = float2(local.x, -local.y) * 0.5 + 0.5;
        ds.uvDdx = float2(0.0);
        ds.uvDdy = float2(0.0);
        if (gradients)
        {
            // World size of a pixel at the surface, over the slant of the surface to the view.
            float slant = max(abs(dot(s.normal, directionToViewer(frame, s.position))), 0.1);
            float footprint = pixelSizeAt(frame, float2(frame.extent) * 0.5, s.position) / slant;
            ds.uvDdx = float2(0.5 * footprint * length(d.rows[0].xyz), 0.0);
            ds.uvDdy = float2(0.0, 0.5 * footprint * length(d.rows[1].xyz));
        }
        MaterialRecord m = frame.materials[d.material];
        float4 baseColor = m.baseColorFactor;
        if (m.baseColorTexture != 0)
        {
            baseColor *= sampleTexture(m.baseColorTexture, m.sampler, ds, lod);
        }
        float alpha = saturate(baseColor.a) * saturate(facing / max(d.cosFade, 1e-4));
        if (alpha <= 0.0)
        {
            continue;
        }
        float metallic = m.metallic;
        float roughness = m.roughness;
        if (m.metalRoughTexture != 0)
        {
            float4 mr = sampleTexture(m.metalRoughTexture, m.sampler, ds, lod);
            roughness *= mr.g;
            metallic *= mr.b;
        }
        float3 emission = m.emissive;
        if (m.emissiveTexture != 0 && any(emission != 0.0))
        {
            emission *= sampleTexture(m.emissiveTexture, m.sampler, ds, lod).rgb;
        }
        result.baseColor = lerp(result.baseColor, max(rec709ToRec2020(baseColor.rgb), float3(0.0)), alpha);
        result.metallic = lerp(result.metallic, saturate(metallic), alpha);
        result.roughness = lerp(result.roughness, clamp(roughness, 0.03, 1.0), alpha);
        result.emission = lerp(result.emission, max(rec709ToRec2020(emission), float3(0.0)), alpha);
        if (m.normalTexture != 0)
        {
            // Tangent frame: u along the decal's +X, v along its -Y, projected onto the surface.
            float3 t = normalize(d.rows[0].xyz);
            t = normalize(t - s.normal * dot(t, s.normal));
            float3 b = cross(s.normal, t);
            float3 n = sampleTexture(m.normalTexture, m.sampler, ds, lod).xyz * 2.0 - 1.0;
            n.xy *= m.normalScale;
            float3 mapped = normalize(t * n.x - b * n.y + s.normal * max(n.z, 1e-4));
            mapped = dot(mapped, s.geometricNormal) > 0.0 ? mapped : s.normal;
            result.normal = normalize(lerp(result.normal, mapped, alpha));
        }
    }
}

MaterialSample evaluateMaterial(FrameConstants* frame, Surface s, float lod)
{
    MaterialRecord m = frame.materials[s.material];
    float4 baseColor = m.baseColorFactor;
    if (m.baseColorTexture != 0)
    {
        baseColor *= sampleTexture(m.baseColorTexture, m.sampler, s, lod);
    }
    float metallic = m.metallic;
    float roughness = m.roughness;
    if (m.metalRoughTexture != 0)
    {
        float4 mr = sampleTexture(m.metalRoughTexture, m.sampler, s, lod);
        roughness *= mr.g;
        metallic *= mr.b;
    }
    float3 emission = m.emissive;
    if (m.emissiveTexture != 0 && any(emission != 0.0))
    {
        emission *= sampleTexture(m.emissiveTexture, m.sampler, s, lod).rgb;
    }
    float3 normal = mappedNormal(s, m.normalTexture, m.sampler, m.normalScale, lod);

    MaterialSample result;
    result.baseColor = max(rec709ToRec2020(baseColor.rgb), float3(0.0));
    result.alpha = saturate(baseColor.a);
    result.metallic = saturate(metallic);
    result.roughness = clamp(roughness, 0.03, 1.0);
    result.specular = m.specular;
    setExtensionDefaults(result);
    result.emission = max(rec709ToRec2020(emission), float3(0.0));
    result.normal = normal;
    result.clearcoatNormal = normal;
    if (kExtendedMaterials && (m.flags & kMaterialExtension) != 0)
    {
        MaterialExtension e = frame.materialExtensions[s.material];
        result.specularColor = max(rec709ToRec2020(e.specularColor), float3(0.0));
        result.ior = e.ior;
        result.transmission = e.transmission;
        if (e.transmissionTexture != 0)
        {
            result.transmission *= sampleTexture(e.transmissionTexture, m.sampler, s, lod).r;
        }
        result.thickness = e.thickness;
        result.dispersion = max(e.dispersion, 0.0);
        if ((m.flags & kMaterialSubsurface) != 0)
        {
            result.subsurfaceRadius = max(rec709ToRec2020(e.subsurfaceRadius), float3(0.0));
        }
        if (e.thicknessTexture != 0)
        {
            result.thickness *= sampleTexture(e.thicknessTexture, m.sampler, s, lod).g;
        }
        result.attenuationColor = saturate(rec709ToRec2020(e.attenuationColor));
        result.attenuationDistance = e.attenuationDistance;
        evaluateExtendedLobes(result, e, s, m.sampler, lod);
        if (e.waveSlope > 0.0)
        {
            result.waveTurn = addWaves(frame, s, e.waveSlope, e.waveLength, result.normal, result.roughness);
        }
    }
    applyDecals(frame, s, lod, result);
    return result;
}

// Texture feedback (docs/geometry.md §6.3). For each texture the material at `s` samples, the finest
// level the pixel's footprint needs, relative to the resident image's mip 0 and offset by
// kFeedbackBias (streaming.cpp maps the slot back to its full chain), minimized into
// feedback[slot]. One pixel of each 4 x 4 block writes per frame, rotating over 16 frames.

bool feedbackPixel(FrameConstants* frame, uint2 pixel)
{
    uint phase = frame.frameIndex % 16u;
    return all((pixel & 3u) == uint2((phase * 3u) % 4u, phase / 4u));
}

void feedbackTexture(uint* feedback, uint texture, Surface s)
{
    if (texture == 0)
    {
        return;
    }
    uint width;
    uint height;
    gSampledTextures[NonUniformResourceIndex(texture)].GetDimensions(width, height);
    float2 size = float2(width, height);
    float footprint = max(length(s.uvDdx * size), length(s.uvDdy * size));
    int level = footprint > 0.0 ? int(floor(log2(footprint))) : -int(kFeedbackBias);
    uint value = uint(clamp(level + int(kFeedbackBias), 0, 31));
    // Neighbouring pixels mostly share the texture: one atomic per wave then. (Min against max,
    // not WaveActiveAllEqual: the vote capability is not enabled.)
    if (WaveActiveMin(texture) == WaveActiveMax(texture))
    {
        value = WaveActiveMin(value);
        if (WaveIsFirstLane())
        {
            InterlockedMin(feedback[texture], value);
        }
        return;
    }
    InterlockedMin(feedback[texture], value);
}

void writeTextureFeedback(FrameConstants* frame, uint* feedback, Surface s, uint2 pixel)
{
    if (feedback == nullptr || !feedbackPixel(frame, pixel))
    {
        return;
    }
    MaterialRecord m = frame.materials[s.material];
    feedbackTexture(feedback, m.baseColorTexture, s);
    feedbackTexture(feedback, m.normalTexture, s);
    feedbackTexture(feedback, m.metalRoughTexture, s);
    feedbackTexture(feedback, m.emissiveTexture, s);
    if ((m.flags & kMaterialToon) != 0 && frame.toonKey != kNoToonKey)
    {
        ToonRecord t = frame.toonMaterials[s.material];
        feedbackTexture(feedback, t.shadeMultiplyTexture, s);
        feedbackTexture(feedback, t.shadingShiftTexture, s);
        feedbackTexture(feedback, t.rimMultiplyTexture, s);
        feedbackTexture(feedback, t.shadowMaskTexture, s);
        feedbackTexture(feedback, t.faceTexture, s);
        feedbackTexture(feedback, t.highlightShiftTexture, s);
    }
    if ((m.flags & kMaterialExtension) == 0)
    {
        return;
    }
    MaterialExtension e = frame.materialExtensions[s.material];
    feedbackTexture(feedback, e.transmissionTexture, s);
    feedbackTexture(feedback, e.thicknessTexture, s);
    feedbackTexture(feedback, e.clearcoatTexture, s);
    feedbackTexture(feedback, e.clearcoatRoughnessTexture, s);
    feedbackTexture(feedback, e.clearcoatNormalTexture, s);
    feedbackTexture(feedback, e.sheenColorTexture, s);
    feedbackTexture(feedback, e.sheenRoughnessTexture, s);
    feedbackTexture(feedback, e.anisotropyTexture, s);
    feedbackTexture(feedback, e.iridescenceTexture, s);
    feedbackTexture(feedback, e.iridescenceThicknessTexture, s);
    feedbackTexture(feedback, e.diffuseTransmissionTexture, s);
    feedbackTexture(feedback, e.diffuseTransmissionColorTexture, s);
}
