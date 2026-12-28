// SPDX-License-Identifier: Apache-2.0
// Storage-image fetches shared by the post-processing passes (docs/rendering.md §11): loads
// clamped to the edge, and bilinear filtering without a sampler (f32 levels need no filterable
// format).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/passes.slang";

float4 loadClamped(uint slot, int2 p, uint2 extent)
{
    return gStorageTextures[slot][uint2(clamp(p, int2(0), int2(extent) - 1))];
}

// Bilinear sample of `slot` at continuous texel coordinate `q` (texel centers at integer + 0.5).
float4 bilinearClamped(uint slot, float2 q, uint2 extent)
{
    float2 t = q - 0.5;
    int2 base = int2(floor(t));
    float2 f = t - float2(base);
    float4 a = lerp(loadClamped(slot, base, extent), loadClamped(slot, base + int2(1, 0), extent), f.x);
    float4 b = lerp(loadClamped(slot, base + int2(0, 1), extent), loadClamped(slot, base + int2(1, 1), extent), f.x);
    return lerp(a, b, f.y);
}

// Bloom over the native `pixel`: `sum`, the half-resolution sum of the levels, over their number.
float3 withBloom(float3 scene, uint2 pixel, uint sum, uint2 sumExtent, float intensity)
{
    float3 bloom = bilinearClamped(sum, (float2(pixel) + 0.5) * 0.5, sumExtent).rgb / float(kBloomLevels);
    return lerp(scene, bloom, intensity);
}
