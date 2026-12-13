// SPDX-License-Identifier: Apache-2.0
// Edge-aware spatial filter over the accumulated radiance (Mirror-0 stand-in for the engine
// denoiser). A 5x5 cross-bilateral kernel weighted by distance, normal and albedo similarity;
// its strength fades as the history grows. Disabled (pass-through) in converge mode, which
// must stay unbiased. In atmosphere mode, surface pixels then receive aerial perspective
// (docs/rendering.md §4.4) in both modes; sky pixels already include it.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/atmosphere.slang";
import "common/fog.slang";
import "common/geometry.slang";

[[vk::push_constant]] ConstantBuffer<SpatialParams> gParams;

// Cross-bilateral 5x5 estimate at surface pixel `id`, blended in by history length.
float3 filter(FrameConstants* frame, uint2 id, float4 center, float distance)
{
    float3 normal = gStorageTextures[gParams.gbuffer.normal][id].xyz;
    float3 albedo = gStorageTextures[gParams.gbuffer.albedo][id].rgb;
    float3 sum = float3(0.0);
    float weights = 0.0;
    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            int2 p = int2(id) + int2(dx, dy);
            if (any(p < 0) || any(p >= int2(frame.extent)))
            {
                continue;
            }
            float d = gStorageTextures[gParams.gbuffer.position][p].w;
            if (d == 0.0)
            {
                continue;
            }
            float3 n = gStorageTextures[gParams.gbuffer.normal][p].xyz;
            float3 a = gStorageTextures[gParams.gbuffer.albedo][p].rgb;
            float w = exp(-abs(d - distance) / (0.02 * distance)) * pow(saturate(dot(n, normal)), 32.0) *
                      exp(-8.0 * dot(abs(a - albedo), float3(1.0)));
            sum += gStorageTextures[gParams.history][p].rgb * w;
            weights += w;
        }
    }
    float strength = saturate(4.0 / center.a);
    return lerp(center.rgb, sum / max(weights, 1e-6), strength);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void spatialMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    float4 center = gStorageTextures[gParams.history][id.xy];
    float distance = gStorageTextures[gParams.gbuffer.position][id.xy].w;
    float2 uv = (float2(id.xy) + 0.5) / float2(frame.extent);
    float3 direction = cameraRay(frame, float2(id.xy) + 0.5);
    if (distance == 0.0)
    {
        gStorageTextures[gParams.output][id.xy] =
            float4(applyFroxelFog(frame, uv, direction, kSkyDistance, center.rgb), 1.0);
        return;
    }
    float3 radiance = gParams.enabled != 0 ? filter(frame, id.xy, center, distance) : center.rgb;
    if ((frame.flags & kFrameAtmosphere) != 0)
    {
        radiance = applyAerialPerspective(frame.sky, uv, distance, radiance);
    }
    radiance = applyFroxelFog(frame, uv, direction, distance, radiance);
    gStorageTextures[gParams.output][id.xy] = float4(radiance, 1.0);
}
