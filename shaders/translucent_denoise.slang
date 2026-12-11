// SPDX-License-Identifier: Apache-2.0
// Temporal and spatial filtering of the refracting translucent layer (docs/rendering.md §9.2),
// between translucent_resolve and the forward blending pass. TAAU alone gave refracting pixels
// about 5 effective samples and, through its 1 / (1 + Y) weight, darkened their noisy input by up
// to 25 % on rough glass; this layer reaches it filtered.
// - translucentTemporalMain reprojects the history with the refracting surface's motion
//   (bilinear, taps kept only on the same instance) and blends with 1 / historyLength, capped by
//   roughness: refracted content moves with the scene behind, not the surface, so smooth glass
//   keeps kSmoothHistory frames and glass at kRoughRoughness and above kRoughHistory. It also
//   sets the reactive mask from the same roughness.
// - translucentSpatialMain runs twice (steps 1 and 2), a 3x3 a-trous tap set on the same instance
//   weighted by normal similarity, on glass at least step * kSpatialRoughness rough. It also
//   fills the half-rate pixels (translucent.slang, kHalfRateRoughness) that have no history yet.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";

[[vk::push_constant]] ConstantBuffer<TranslucentDenoiseParams> gParams;

static const float kSmoothHistory = 2.0;
static const float kRoughHistory = 32.0;
static const float kRoughRoughness = 0.3;
// Reactive of mirror-smooth refracting pixels, falling to 0 at kRoughRoughness.
static const float kSmoothReactive = 0.25;
static const float kSpatialRoughness = 0.1;
static const float kNormalPower = 32.0;

float roughShare(float roughness)
{
    return saturate(roughness / kRoughRoughness);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void translucentTemporalMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent))
    {
        return;
    }
    uint instance = gStorageTexturesUint[gParams.visibility][pixel].x;
    gStorageTexturesUint[gParams.instancesOut][pixel] = uint4(instance, 0, 0, 0);
    if (instance == kInvalidInstance)
    {
        return;
    }
    float4 current = gStorageTextures[gParams.layer][pixel];
    float rough = roughShare(gStorageTextures[gParams.guide][pixel].w);
    float3 history = float3(0.0);
    float length = 0.0;
    if (gParams.historyValid != 0)
    {
        float2 previous = previousPixel(frame, pixel, gStorageTextures[gParams.motion][pixel].xy) - 0.5;
        int2 base = int2(floor(previous));
        float2 f = previous - float2(base);
        float weightSum = 0.0;
        float4 sum = float4(0.0);
        for (uint k = 0; k < 4; ++k)
        {
            int2 tap = base + int2(k & 1u, k >> 1u);
            if (any(tap < 0) || any(tap >= int2(frame.extent)) ||
                gStorageTexturesUint[gParams.instancesIn][tap].x != instance)
            {
                continue;
            }
            float w = ((k & 1u) != 0 ? f.x : 1.0 - f.x) * ((k >> 1u) != 0 ? f.y : 1.0 - f.y);
            sum += gStorageTextures[gParams.historyIn][tap] * w;
            weightSum += w;
        }
        if (weightSum > 0.1)
        {
            history = sum.rgb / weightSum;
            length = sum.a / weightSum;
        }
    }
    // Alpha 0: the resolve traced no sample here (half rate). The history stands in for it, or
    // without one the spatial pass fills the pixel from its traced neighbors.
    bool sampled = current.a > 0.0;
    float3 filtered = history;
    if (sampled)
    {
        length = min(length + 1.0, lerp(kSmoothHistory, kRoughHistory, rough));
        filtered = lerp(history, current.rgb, 1.0 / length);
    }
    gStorageTextures[gParams.historyOut][pixel] = float4(filtered, length);
    gStorageTextures[gParams.layer][pixel] = float4(filtered, length > 0.0 ? 1.0 : 0.0);
    float reactive = gStorageTextures[gParams.reactive][pixel].x;
    if ((frame.flags & kFrameIndirectLighting) != 0)
    {
        gStorageTextures[gParams.reactive][pixel] = float4(max(reactive, kSmoothReactive * (1.0 - rough)));
    }
}

[shader("compute")]
[numthreads(8, 8, 1)]
void translucentSpatialMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent))
    {
        return;
    }
    // Step 1 filters layer into scratch, step 2 scratch back into layer.
    uint source = gParams.step == 1 ? gParams.layer : gParams.scratch;
    uint target = gParams.step == 1 ? gParams.scratch : gParams.layer;
    float4 center = gStorageTextures[source][pixel];
    uint instance = gStorageTexturesUint[gParams.visibility][pixel].x;
    float4 guide = instance != kInvalidInstance ? gStorageTextures[gParams.guide][pixel] : float4(0.0);
    if (instance == kInvalidInstance || guide.w < kSpatialRoughness * float(gParams.step))
    {
        gStorageTextures[target][pixel] = center;
        return;
    }
    float4 sum = float4(0.0);
    float weightSum = 0.0;
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            int2 tap = int2(pixel) + int2(x, y) * int(gParams.step);
            if (any(tap < 0) || any(tap >= int2(frame.extent)) ||
                gStorageTexturesUint[gParams.visibility][tap].x != instance)
            {
                continue;
            }
            float kernel = (x == 0 ? 0.5 : 0.25) * (y == 0 ? 0.5 : 0.25);
            float3 normal = gStorageTextures[gParams.guide][tap].xyz;
            // Pixels with neither a sample nor a history (alpha 0) take no part.
            float4 value = gStorageTextures[source][tap];
            float w = kernel * value.a * pow(saturate(dot(normal, guide.xyz)), kNormalPower);
            sum += value * w;
            weightSum += w;
        }
    }
    gStorageTextures[target][pixel] = weightSum > 0.0 ? sum / weightSum : center;
}
