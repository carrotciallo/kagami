// SPDX-License-Identifier: Apache-2.0
// Edge-aware spatial filter over the accumulated radiance (Mirror-0 stand-in for the engine
// denoiser). A 5x5 cross-bilateral kernel weighted by distance, normal and albedo similarity;
// its strength fades as the history grows. Disabled (pass-through) in converge mode, which
// must stay unbiased.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<SpatialParams> gParams;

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
    if (gParams.enabled == 0 || distance == 0.0)
    {
        gStorageTextures[gParams.output][id.xy] = float4(center.rgb, 1.0);
        return;
    }
    float3 normal = gStorageTextures[gParams.gbuffer.normal][id.xy].xyz;
    float3 albedo = gStorageTextures[gParams.gbuffer.albedo][id.xy].rgb;
    float3 sum = float3(0.0);
    float weights = 0.0;
    for (int dy = -2; dy <= 2; ++dy)
    {
        for (int dx = -2; dx <= 2; ++dx)
        {
            int2 p = int2(id.xy) + int2(dx, dy);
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
    float3 filtered = lerp(center.rgb, sum / max(weights, 1e-6), strength);
    gStorageTextures[gParams.output][id.xy] = float4(filtered, 1.0);
}
