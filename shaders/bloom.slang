// SPDX-License-Identifier: Apache-2.0
// Bloom (docs/rendering.md §11): a kBloomLevels-level chain over the native linear radiance.
// bloomDownMain halves a level with a separable [1 3 3 1] / 8 tent (16 texels); bloomUpMain adds
// each level to the bilinear 2x upsample of the next smaller level's sum; bloomCompositeMain
// upsamples the half-resolution sum, divides it by kBloomLevels and writes
// lerp(scene, bloom, intensity). Every filter's weights sum to 1 and every source texel spreads
// the same total weight, so the bloom image keeps the scene's mean radiance (up to the clamped
// borders) and the composite conserves energy. Level i + 1 is level i halved and rounded up, and
// every level stays on the exact 2x grid of the one above it (texel j covers texels 2j and 2j + 1):
// scaling by the extent ratio instead would shift odd-sized levels toward their center.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<BloomParams> gParams;

float3 load(uint slot, int2 p, uint2 extent)
{
    return gStorageTextures[slot][uint2(clamp(p, int2(0), int2(extent) - 1))].rgb;
}

// Bilinear sample of `slot` at continuous texel coordinate `q` (texel centers at integer + 0.5).
float3 bilinear(uint slot, float2 q, uint2 extent)
{
    float2 t = q - 0.5;
    int2 base = int2(floor(t));
    float2 f = t - float2(base);
    float3 a = lerp(load(slot, base, extent), load(slot, base + int2(1, 0), extent), f.x);
    float3 b = lerp(load(slot, base + int2(0, 1), extent), load(slot, base + int2(1, 1), extent), f.x);
    return lerp(a, b, f.y);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void bloomDownMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gParams.targetExtent))
    {
        return;
    }
    static const float kTent[4] = { 1.0, 3.0, 3.0, 1.0 };
    int2 origin = int2(id.xy) * 2 - 1;
    float3 sum = float3(0.0);
    for (int y = 0; y < 4; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            sum += kTent[x] * kTent[y] * load(gParams.source, origin + int2(x, y), gParams.sourceExtent);
        }
    }
    gStorageTextures[gParams.target][id.xy] = float4(sum / 64.0, 1.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void bloomUpMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gParams.targetExtent))
    {
        return;
    }
    float2 q = (float2(id.xy) + 0.5) * 0.5;
    float3 sum = gStorageTextures[gParams.added][id.xy].rgb + bilinear(gParams.source, q, gParams.sourceExtent);
    gStorageTextures[gParams.target][id.xy] = float4(sum, 1.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void bloomCompositeMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gParams.targetExtent))
    {
        return;
    }
    float2 q = (float2(id.xy) + 0.5) * 0.5;
    float3 bloom = bilinear(gParams.source, q, gParams.sourceExtent) / float(kBloomLevels);
    float4 scene = gStorageTextures[gParams.added][id.xy];
    gStorageTextures[gParams.target][id.xy] = float4(lerp(scene.rgb, bloom, gParams.intensity), scene.a);
}
