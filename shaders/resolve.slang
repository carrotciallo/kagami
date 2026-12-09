// SPDX-License-Identifier: Apache-2.0
// Compute material resolve over the Visibility Buffer (Charter §9.1): reconstructs the surface of
// each pixel analytically from its triangle, evaluates the material, and writes the G-buffer. It
// also seeds the direct-radiance target with emission (or, for empty pixels, the environment and
// any sun disk); the direct pass adds light contributions on top.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/atmosphere.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/material.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<ResolveParams> gParams;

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
        gStorageTextures[gParams.radiance][id.xy] = float4(background, 1.0);
        return;
    }
    Surface s = visBufferSurface(frame, vis, id.xy);
    MaterialSample m = evaluateMaterial(frame, s, 0.0);
    gStorageTextures[gParams.gbuffer.position][id.xy] = float4(s.position, length(s.position));
    gStorageTextures[gParams.gbuffer.normal][id.xy] = float4(m.normal, m.roughness);
    gStorageTextures[gParams.gbuffer.geometric][id.xy] = float4(s.geometricNormal, m.metallic);
    gStorageTextures[gParams.gbuffer.albedo][id.xy] = float4(m.baseColor, m.specular);
    gStorageTextures[gParams.radiance][id.xy] = float4(m.emission, 1.0);
}
