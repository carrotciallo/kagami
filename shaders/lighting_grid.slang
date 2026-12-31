// SPDX-License-Identifier: Apache-2.0
// The lighting grid (docs/rendering.md §6.4): lighting_inputs picks the lit pixel of every block of the
// frame, which resolve then shades again for the grid, and translucent_upsample spreads its refracting layer over the frame. dn_compose
// (denoise_filter.slang) does so for the opaque light.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<LightingInputsParams> gInputs;
[[vk::push_constant]] ConstantBuffer<TranslucentUpsampleParams> gUpsample;

[shader("compute")]
[numthreads(8, 8, 1)]
void lightingInputsMain(uint3 id : SV_DispatchThreadID)
{
    LightingInputsParams p = gInputs;
    if (any(id.xy >= p.lighting.extent))
    {
        return;
    }
    uint2 from = min(id.xy * p.divisor + p.pick, p.frame.extent - 1);
    gStorageTexturesUint[p.targetVisibility][id.xy] = gStorageTexturesUint[p.sourceVisibility][from];
    if (p.glass != 0)
    {
        gStorageTextures[p.targetMotion][id.xy] = gStorageTextures[p.sourceMotion][from] / float(p.divisor);
        gStorageTextures[p.targetReactive][id.xy] = float4(0.0);
    }
}

// Each refracting pixel takes the layer of the lit pixels around it that show the same instance; one
// further out where none of the nearest four does.
[shader("compute")]
[numthreads(8, 8, 1)]
void translucentUpsampleMain(uint3 id : SV_DispatchThreadID)
{
    TranslucentUpsampleParams p = gUpsample;
    FrameConstants* frame = p.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    uint instance = gStorageTexturesUint[p.visibility][id.xy].x;
    if (instance == kInvalidInstance)
    {
        gStorageTextures[p.layer][id.xy] = float4(0.0);
        return;
    }
    float2 at = (float2(id.xy) + 0.5 + frame.jitter) / float(p.divisor) - 0.5 - p.lighting.jitter;
    int2 last = int2(p.lighting.extent) - 1;
    int2 middle = int2(round(at));
    float4 sum = float4(0.0);
    float weights = 0.0;
    float reactive = 0.0;
    float best = 0.0;
    uint2 nearest = uint2(0);
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            int2 qi = middle + int2(x, y);
            if (any(qi < 0) || any(qi > last))
            {
                continue;
            }
            uint2 q = uint2(qi);
            uint other = gStorageTexturesUint[p.litVisibility][q].x;
            if (other == kInvalidInstance)
            {
                continue;
            }
            float2 tent = max(1.0 - abs(float2(qi) - at), float2(1e-2));
            float w = tent.x * tent.y * (other == instance ? 1.0 : 1e-4);
            sum += gStorageTextures[p.litLayer][q] * w;
            reactive += gStorageTextures[p.litReactive][q].x * w;
            weights += w;
            if (w > best)
            {
                best = w;
                nearest = q;
            }
        }
    }
    if (weights <= 0.0)
    {
        gStorageTextures[p.layer][id.xy] = float4(0.0);
        return;
    }
    gStorageTextures[p.layer][id.xy] = sum / weights;
    gStorageTextures[p.motion][id.xy] = gStorageTextures[p.litMotion][nearest] * float(p.divisor);
    float before = gStorageTextures[p.reactive][id.xy].x;
    gStorageTextures[p.reactive][id.xy] = float4(max(before, reactive / weights));
}
