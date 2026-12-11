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
//   On glass the spatial pass filters, it first clamps fireflies: rare bright samples (sunlight
//   through two rough interfaces) carry several percent of rough glass's energy, so what the
//   clamp removes returns as a per-instance gain (translucentGainMain) instead of being lost.
// - translucentSpatialMain runs three times (steps 1, 2 and 4: historyOut -> layer -> scratch ->
//   layer), a 3x3 a-trous tap set on the same instance weighted by normal similarity and
//   stopped at path-roughness edges: step 1 on glass whose path is at least kSpatialRoughness
//   rough, steps 2 and 4 at twice that. It also fills the half-rate pixels (translucent.slang,
//   kHalfRateRoughness) that have no history yet. The layer holds refraction only; step 4 adds
//   the resolve's reflection back unfiltered (tracedReflection), so highlights keep their shape.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/geometry.slang";

[[vk::push_constant]] ConstantBuffer<TranslucentDenoiseParams> gParams;

static const float kSmoothHistory = 2.0;
static const float kRoughHistory = 32.0;
static const float kRoughRoughness = 0.3;
// Reactive of mirror-smooth refracting pixels, falling to 0 at kRoughRoughness.
static const float kSmoothReactive = 0.25;
static const float kSpatialRoughness = 0.1;
static const float kNormalPower = 32.0;
static const float kRoughnessEdge = 0.1; // Path roughness difference that stops the filter.
// Fireflies (glass the spatial pass filters): a sample keeps at most kFireflyRatio times the
// brightest traced neighbor on its instance. What it loses goes back as a per-instance gain
// (translucentGainMain), so the instance keeps its energy without the blots.
static const float kFireflyRatio = 4.0;
static const float kEnergyScale = 256.0;   // Fixed point of the per-instance luminance sums.
static const float kMaxEnergy = 65536.0;   // Per sample, so the sums cannot overflow.
static const float kGainBlend = 1.0 / 16.0;

float roughShare(float roughness)
{
    return saturate(roughness / kRoughRoughness);
}

float brightestNeighbor(uint2 pixel, uint instance, uint2 extent)
{
    float brightest = -1.0;
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            int2 tap = int2(pixel) + int2(x, y);
            if ((x == 0 && y == 0) || any(tap < 0) || any(tap >= int2(extent)) ||
                gStorageTexturesUint[gParams.visibility][tap].x != instance)
            {
                continue;
            }
            float4 neighbor = gStorageTextures[gParams.layer][tap];
            if (neighbor.a > 0.0)
            {
                brightest = max(brightest, luminance(neighbor.rgb));
            }
        }
    }
    return brightest;
}

void addEnergy(uint instance, float kept, float clamped)
{
    uint unused;
    InterlockedAdd(gParams.energy[2 * instance], uint(min(kept, kMaxEnergy) * kEnergyScale), unused);
    if (clamped > 0.0)
    {
        InterlockedAdd(gParams.energy[2 * instance + 1], uint(min(clamped, kMaxEnergy) * kEnergyScale), unused);
    }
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
    float roughness = gStorageTextures[gParams.guide][pixel].w;
    float rough = roughShare(roughness);
    if (current.a > 0.0 && roughness >= kSpatialRoughness)
    {
        float y = luminance(current.rgb);
        float limit = kFireflyRatio * brightestNeighbor(pixel, instance, frame.extent);
        float kept = limit >= 0.0 ? min(y, limit) : y;
        addEnergy(instance, kept, y - kept);
        current.rgb *= y > 0.0 ? kept / y : 0.0;
    }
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
    // The spatial pass reads the filtered value from historyOut.
    gStorageTextures[gParams.historyOut][pixel] = float4(filtered, length);
    float reactive = gStorageTextures[gParams.reactive][pixel].x;
    if ((frame.flags & kFrameIndirectLighting) != 0)
    {
        gStorageTextures[gParams.reactive][pixel] = float4(max(reactive, kSmoothReactive * (1.0 - rough)));
    }
}

// Step 1 reads the temporal result (alpha 1 where it has a history), with its instance's gain
// where translucentTemporalMain clamps; steps 2 and 4 the previous step's.
float4 spatialSource(int2 pixel, uint instance)
{
    if (gParams.step == 1)
    {
        float4 h = gStorageTextures[gParams.historyOut][pixel];
        bool clamped = gStorageTextures[gParams.guide][pixel].w >= kSpatialRoughness;
        return float4(h.rgb * (clamped ? gParams.gain[instance] : 1.0), h.a > 0.0 ? 1.0 : 0.0);
    }
    return gStorageTextures[gParams.step == 2 ? gParams.layer : gParams.scratch][pixel];
}

// The resolve's reflection, or where the half-rate checkerboard skipped it, the mean of its four
// edge neighbors on the instance (all traced, the checkerboard alternating).
float3 tracedReflection(uint2 pixel, uint instance, uint2 extent)
{
    float4 center = gStorageTextures[gParams.reflection][pixel];
    if (center.a > 0.0)
    {
        return center.rgb;
    }
    float4 sum = float4(0.0);
    for (uint k = 0; k < 4; ++k)
    {
        int2 tap = int2(pixel) + int2(k == 0 ? -1 : k == 1 ? 1 : 0, k == 2 ? -1 : k == 3 ? 1 : 0);
        if (any(tap < 0) || any(tap >= int2(extent)) || gStorageTexturesUint[gParams.visibility][tap].x != instance)
        {
            continue;
        }
        sum += gStorageTextures[gParams.reflection][tap];
    }
    return sum.a > 0.0 ? sum.rgb / sum.a : float3(0.0);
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
    // Pixels without a refracting surface keep the layer the resolve cleared.
    uint instance = gStorageTexturesUint[gParams.visibility][pixel].x;
    if (instance == kInvalidInstance)
    {
        return;
    }
    uint target = gParams.step == 2 ? gParams.scratch : gParams.layer;
    float4 center = spatialSource(int2(pixel), instance);
    float4 guide = gStorageTextures[gParams.guide][pixel];
    // The last step adds the reflection back, outside the refraction's wide filter.
    float4 reflection =
        gParams.step == 4 ? float4(tracedReflection(pixel, instance, frame.extent), 0.0) : float4(0.0);
    if (guide.w < kSpatialRoughness * float(min(gParams.step, 2u)))
    {
        gStorageTextures[target][pixel] = center + reflection;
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
            float4 tapGuide = gStorageTextures[gParams.guide][tap];
            float3 normal = tapGuide.xyz;
            // Pixels with neither a sample nor a history (alpha 0) take no part.
            float4 value = spatialSource(tap, instance);
            // Path roughness edges: smooth glass keeps its sharp refractions beside rough ones.
            float w = kernel * value.a * pow(saturate(dot(normal, guide.xyz)), kNormalPower) *
                      saturate(1.0 - abs(tapGuide.w - guide.w) / kRoughnessEdge);
            sum += value * w;
            weightSum += w;
        }
    }
    gStorageTextures[target][pixel] = (weightSum > 0.0 ? sum / weightSum : center) + reflection;
}

// Per instance: the gain that returns the energy translucentTemporalMain clamped off.
[shader("compute")]
[numthreads(64, 1, 1)]
void translucentGainMain(uint3 id : SV_DispatchThreadID)
{
    uint instance = id.x;
    if (instance >= gParams.instanceCount)
    {
        return;
    }
    float kept = float(gParams.energy[2 * instance]);
    float clamped = float(gParams.energy[2 * instance + 1]);
    float gain = gParams.historyValid != 0 ? gParams.gain[instance] : 1.0;
    if (kept > 0.0)
    {
        float frameGain = (kept + clamped) / kept;
        gain = gParams.historyValid != 0 ? lerp(gain, frameGain, kGainBlend) : frameGain;
    }
    gParams.gain[instance] = gain;
}
