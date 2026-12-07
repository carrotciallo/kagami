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
    float metallic;
    float roughness;  // Perceptual roughness.
    float specular;   // Dielectric F0 scale.
    float3 emission;  // Linear Rec.2020 nits.
    float3 normal;    // Shading normal after normal mapping, same hemisphere as the geometry.
};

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
    result.metallic = saturate(metallic);
    result.roughness = clamp(roughness, 0.03, 1.0);
    result.specular = m.specular;
    result.emission = max(rec709ToRec2020(emission), float3(0.0));
    result.normal = normal;
    return result;
}
