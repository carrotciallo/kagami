// SPDX-License-Identifier: Apache-2.0
// Compute material resolve over the Visibility Buffer (Charter §9.1): reconstructs the surface of
// each pixel analytically from its triangle, evaluates the material, and writes the G-buffer. It
// also writes the demodulation factors and the pre-exposed emission (or, for empty pixels, the
// environment and any sun disk), and clears the two lighting signals (docs/rendering.md §6.1).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/atmosphere.slang";
import "common/bsdf.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/material.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<ResolveParams> gParams;

void writeSignals(uint2 pixel, float3 diffuseAlbedo, float3 specularAlbedo, float3 emission)
{
    SignalSlots s = gParams.signals;
    gStorageTextures[s.diffuse][pixel] = float4(0.0, 0.0, 0.0, kMaxHitDistance);
    gStorageTextures[s.specular][pixel] = float4(0.0, 0.0, 0.0, kMaxHitDistance);
    gStorageTextures[s.diffuseAlbedo][pixel] = float4(diffuseAlbedo, 1.0);
    gStorageTextures[s.specularAlbedo][pixel] = float4(specularAlbedo, 1.0);
    gStorageTextures[s.emission][pixel] = float4(emission, 1.0);
}

// Roughness written to the G-buffer as the specular guide of the denoiser and of ray
// reconstruction. The specular signal of a coated material holds the coat's sharp reflection on top
// of the base lobe, so the guide takes the smoother of the two; it stays out of the mirror class
// unless the base is a mirror, because the base lobe's noise still needs the glossy filters.
// loadGBuffer evaluates coated (extended) materials again, so lighting keeps the base roughness.
float specularGuideRoughness(MaterialSample m)
{
    if (m.clearcoat <= 0.0 || m.roughness < kMirrorRoughness)
    {
        return m.roughness;
    }
    return max(min(m.roughness, m.clearcoatRoughness), kMirrorRoughness);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void resolveMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    uint2 vis = gStorageTexturesUint[gParams.visibility][id.xy].xy;
    if (vis.x == kInvalidInstance)
    {
        gStorageTextures[gParams.gbuffer.position][id.xy] = float4(0.0);
        gStorageTextures[gParams.gbuffer.normal][id.xy] = float4(0.0);
        gStorageTextures[gParams.gbuffer.geometric][id.xy] = float4(0.0);
        gStorageTextures[gParams.gbuffer.albedo][id.xy] = float4(0.0);
        float3 d = cameraRay(frame, float2(id.xy) + 0.5);
        float3 background = environmentRadiance(frame, d) + directionalDisks(frame, d);
        writeSignals(id.xy, float3(1.0), float3(1.0), background * frame.exposure);
        return;
    }
    Surface s = visBufferSurface(frame, vis, id.xy);
    MaterialSample m = evaluateMaterial(frame, s, 0.0);
    gStorageTextures[gParams.gbuffer.position][id.xy] = float4(s.position, length(s.position));
    gStorageTextures[gParams.gbuffer.normal][id.xy] = float4(m.normal, specularGuideRoughness(m));
    gStorageTextures[gParams.gbuffer.geometric][id.xy] = float4(s.geometricNormal, m.metallic);
    gStorageTextures[gParams.gbuffer.albedo][id.xy] = float4(m.baseColor, m.specular);
    float3 v = -normalize(s.position);
    BsdfLobes lobes = decompose(frame.bsdfLuts, m, v, false);
    writeSignals(id.xy, max(diffuseAlbedo(lobes), float3(1e-3)), max(specularAlbedo(lobes, dot(m.normal, v)), float3(1e-3)),
                 m.emission * frame.exposure);
}
