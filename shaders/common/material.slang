// SPDX-License-Identifier: Apache-2.0
// glTF metallic-roughness material evaluation (Charter §10.3, §11.1). Color textures and factors
// are Rec.709; the product is converted to the Rec.2020 working space after sampling.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/geometry.slang";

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
    float3 normal = s.normal;
    if (m.normalTexture != 0 && dot(s.tangent.xyz, s.tangent.xyz) > 0.0)
    {
        float3 t = sampleTexture(m.normalTexture, m.sampler, s, lod).xyz * 2.0 - 1.0;
        t.xy *= m.normalScale;
        float3 tangent = normalize(s.tangent.xyz - s.normal * dot(s.tangent.xyz, s.normal));
        float3 bitangent = cross(s.normal, tangent) * s.tangent.w;
        float3 mapped = normalize(tangent * t.x + bitangent * t.y + s.normal * max(t.z, 1e-4));
        // Keep the mapped normal on the visible side of the geometry.
        normal = dot(mapped, s.geometricNormal) > 0.0 ? mapped : s.normal;
    }

    MaterialSample result;
    result.baseColor = max(rec709ToRec2020(baseColor.rgb), float3(0.0));
    result.alpha = saturate(baseColor.a);
    result.metallic = saturate(metallic);
    result.roughness = clamp(roughness, 0.03, 1.0);
    result.specular = m.specular;
    setExtensionDefaults(result);
    if ((m.flags & kMaterialExtension) != 0)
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
        if (e.thicknessTexture != 0)
        {
            result.thickness *= sampleTexture(e.thicknessTexture, m.sampler, s, lod).g;
        }
        result.attenuationColor = saturate(rec709ToRec2020(e.attenuationColor));
        result.attenuationDistance = e.attenuationDistance;
    }
    result.emission = max(rec709ToRec2020(emission), float3(0.0));
    result.normal = normal;
    return result;
}
