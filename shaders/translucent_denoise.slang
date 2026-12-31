// SPDX-License-Identifier: Apache-2.0
// Temporal and spatial filtering of the refracting translucent layer (docs/rendering.md §9.2),
// between translucent_resolve and the forward blending pass. TAAU alone gave refracting pixels
// about 5 effective samples and, through its 1 / (1 + Y) weight, darkened their noisy input by up
// to 25 % on rough glass; this layer reaches it filtered.
// - translucentTemporalMain first tracks the refraction: the image a delta surface shows moves
//   with its anchor (TranslucentResolveParams::anchor), not the surface, so it searches the
//   previous frame's anchors for this frame's (trackAnchor) and writes the motion found, which
//   TAAU reads too. It reprojects the history with that motion (taps kept only on the same
//   instance and compatible refraction anchors). The bilinear estimate blends with 1 / historyLength,
//   capped by path roughness up to kRoughHistory at kRoughRoughness. Tracked smooth paths keep
//   kTrackedSmoothHistory frames and leave the rest to TAAU (no reactive mask). An untracked
//   refraction falls back to surface motion with a short history and a reactive mask.
//   On glass the spatial pass filters, it first clamps fireflies: rare bright samples (sunlight
//   through two rough interfaces) carry several percent of rough glass's energy, so what the
//   clamp removes returns as a per-instance gain (translucentGainMain) instead of being lost.
// - translucentSpatialMain runs three times (step 1, 2 and 4: historyOut -> layer -> scratch ->
//   layer), a 3x3 a-trous tap set on the same instance weighted by normal similarity and
//   stopped at path-roughness edges: step 1 on glass whose path is at least kSpatialRoughness
//   rough, steps 2 and 4 at twice that. Step 4 spaces its taps 6 pixels apart and stops at
//   refraction luminance edges. Smooth refractions with an anchor take all three steps, stopped
//   where the anchors part (anchorFootprint) and at 4x luminance steps. It also fills the
//   half-rate pixels (translucent.slang, kHalfRateRoughness) that have no history yet. The layer
//   holds refraction only; step 4 adds the resolve's reflection back unfiltered
//   (tracedReflection), so highlights keep their shape. Rough glass anchored on itself is the
//   exception: the temporal pass takes its reflection in.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/pixel_samples.slang";

[[vk::push_constant]] ConstantBuffer<TranslucentDenoiseParams> gParams;

static const float kSmoothHistory = 2.0;
static const float kTrackedSmoothHistory = 8.0;
static const float kGridSmoothHistory = 16.0; // The same on a lighting grid, which gives TAAU a 32nd of the samples.
static const float kGuessedHistory = 4.0;
// Glass that stays within kStillMotion pixels of its place, and shows nothing that moves, reads its history where it
// was, which blurs nothing, so that grows until the noise of the lamps behind the glass is gone. Whatever the anchors
// say: a wine glass shows another instance with every jitter, and had no history at all.
static const float kStillHistory = 48.0;
static const float kStillMotion = 0.1;
static const float kSwitchedHistory = 2.0; // What a history counts for where lamps have come on or gone out.
// Anchor search: Gauss-Newton steps over the previous anchors, each at most kAnchorStep pixels;
// found when the linearized anchor is within kAnchorTolerance pixel footprints of the target.
static const uint kAnchorIterations = 4;
static const float kAnchorStep = 8.0;
static const float kAnchorTolerance = 0.5;
static const float kRoughHistory = 32.0;
static const float kRoughRoughness = 0.3;
// Reactive of mirror-smooth refracting pixels, falling to 0 at kRoughRoughness.
static const float kSmoothReactive = 0.25;
static const float kSpatialRoughness = 0.1;
static const float kNormalPower = 32.0;
static const float kRoughnessEdge = 0.1; // Path roughness difference that stops the filter.
// Smooth refractions: a tap's anchor may lie kAnchorSpread times the adjacent
// pixels' anchor distance per pixel of offset. Taps more than 4 times brighter or darker
// (relative difference 0.6) take no part: a refracted sun would otherwise spread over 5 pixels.
static const float kAnchorSpread = 2.0;
static const float kThroughEdge = 4.0; // One over the difference of what the glass lets through that stops the filter.
static const float kSmoothLuminanceEdge = 0.6;
// Fireflies (glass the spatial pass filters): a sample keeps at most kFireflyRatio times the
// brightest traced neighbor on its instance. What it loses goes back as a per-instance gain
// (translucentGainMain), so the instance keeps its energy without the blots.
static const float kFireflyRatio = 4.0;
// Fixed point of per-instance luminance sums: at most 512 per pixel so 4K (8.3M px) stays < 2^32.
static const float kEnergyScale = 16.0;
static const float kMaxEnergy = 32.0;
static const float kGainBlend = 1.0 / 16.0;

// Whether the history takes the reflection in with the refraction. Rough glass anchors on itself (`anchor` < 0):
// its reflection is as rough and noisy as its refraction, and unfiltered it left a band of grain along the frosted
// sphere's silhouette. A lighting grid hits the small reflections of lamps in one frame of many.
bool holdsReflection(FrameConstants* frame, float anchor)
{
    return anchor < 0.0 || (frame.flags & kFrameLightingGrid) != 0;
}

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

// The previous anchor at `q`, if it is on the anchor instance `id` (abs of the w channel).
bool previousAnchor(int2 q, float id, out float3 anchor)
{
    anchor = float3(0.0);
    if (any(q < 0) || any(q >= int2(gParams.frame.prevInternalExtent)))
    {
        return false;
    }
    float4 a = gStorageTextures[gParams.anchorIn][q];
    anchor = a.xyz;
    return abs(a.w) == id;
}

// The derivative of the previous anchors along `axis` at `q` (one pixel), forward or backward.
bool anchorDerivative(int2 q, int2 axis, float id, float3 centre, out float3 derivative)
{
    float3 a;
    derivative = float3(0.0);
    if (previousAnchor(q + axis, id, a))
    {
        derivative = a - centre;
        return true;
    }
    if (previousAnchor(q - axis, id, a))
    {
        derivative = centre - a;
        return true;
    }
    return false;
}

// The texel nearest `r` that holds an anchor on `id`, the one closest to `target` among its 3x3
// when `r`'s own is on another (steps land across the image's edges).
bool anchorTexel(float2 r, float4 target, float id, out int2 q, out float3 anchor)
{
    q = int2(floor(r));
    if (previousAnchor(q, id, anchor))
    {
        return true;
    }
    int2 centre = q;
    float best = 1e30;
    for (uint k = 0; k < 9; ++k)
    {
        int2 tap = centre + int2(int(k % 3u) - 1, int(k / 3u) - 1);
        float3 a;
        if (k != 4u && previousAnchor(tap, id, a) && length(a - target.xyz) < best)
        {
            best = length(a - target.xyz);
            q = tap;
            anchor = a;
        }
    }
    return best < 1e30;
}

// Where the previous frame showed `target` (an anchor, instance + 1 in w), in previousRaster
// coordinates, starting from the surface's previous position `start`: Gauss-Newton on the
// previous anchors, linearized at each step's texel.
bool trackAnchor(float4 target, float2 start, out float2 found)
{
    found = start;
    float id = abs(target.w);
    float2 r = start;
    for (uint i = 0; i < kAnchorIterations; ++i)
    {
        int2 q;
        float3 a;
        float3 dx;
        float3 dy;
        if (!anchorTexel(r, target, id, q, a) || !anchorDerivative(q, int2(1, 0), id, a, dx) ||
            !anchorDerivative(q, int2(0, 1), id, a, dy))
        {
            return false;
        }
        float3 e = target.xyz - a;
        float xx = dot(dx, dx);
        float xy = dot(dx, dy);
        float yy = dot(dy, dy);
        float det = xx * yy - xy * xy;
        if (!(det > 1e-6 * xx * yy))
        {
            return false;
        }
        float2 step = float2(yy * dot(dx, e) - xy * dot(dy, e), xx * dot(dy, e) - xy * dot(dx, e)) / det;
        float residual = length(e - dx * step.x - dy * step.y);
        float2 offset = clamp(step, -kAnchorStep, kAnchorStep);
        r = float2(q) + 0.5 + offset;
        if (all(abs(step) <= 1.0) && residual <= kAnchorTolerance * sqrt(min(xx, yy)))
        {
            found = r;
            return true;
        }
    }
    return false;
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
    uint historyId = instance == kInvalidInstance ? kInvalidInstance : frame.instances[instance].historyId;
    gStorageTexturesUint[gParams.instancesOut][pixel] = uint4(historyId, 0, 0, 0);
    if (instance == kInvalidInstance)
    {
        return;
    }
    float4 current = gStorageTextures[gParams.layer][pixel];
    float roughness = gStorageTextures[gParams.guide][pixel].w;
    float rough = roughShare(roughness);
    float4 anchor = gStorageTextures[gParams.anchorOut][pixel];
    bool grid = (frame.flags & kFrameLightingGrid) != 0;
    if (current.a > 0.0 && roughness >= kSpatialRoughness)
    {
        float y = luminance(current.rgb);
        float limit = kFireflyRatio * brightestNeighbor(pixel, instance, frame.extent);
        float kept = limit >= 0.0 ? min(y, limit) : y;
        addEnergy(historyId, kept, y - kept);
        current.rgb *= y > 0.0 ? kept / y : 0.0;
    }
    if (current.a > 0.0 && holdsReflection(frame, anchor.w))
    {
        // After the firefly clamp, whose gain spreads what it removes over the whole instance.
        current.rgb += gStorageTextures[gParams.reflection][pixel].rgb;
    }
    // Anchored on the surface itself (w < 0), the surface motion is the image's. Without an anchor
    // (a stray reflection was sampled), a neighbor's on the same surface stands in, offset by the
    // pixel between them.
    int2 offset = int2(0);
    for (uint k = 0; k < 9 && anchor.w == 0.0; ++k)
    {
        int2 tap = int2(pixel) + int2(int(k % 3u) - 1, int(k / 3u) - 1);
        if (k != 4u && all(tap >= 0) && all(tap < int2(frame.extent)) &&
            gStorageTexturesUint[gParams.visibility][tap].x == instance)
        {
            float4 a = gStorageTextures[gParams.anchorOut][tap];
            anchor = a.w > 0.0 ? a : anchor;
            offset = a.w > 0.0 ? tap - int2(pixel) : offset;
        }
    }
    float2 previous = previousPixel(frame, pixel, gStorageTextures[gParams.motion][pixel].xy);
    float2 unjitter = frame.jitter * float2(frame.prevInternalExtent) / float2(frame.extent) - frame.prevJitter;
    bool still = all(frame.extent == frame.prevInternalExtent) && current.a != kMovingAlpha &&
                 distance(previous - unjitter - 0.5, float2(pixel)) < kStillMotion;
    bool tracked = anchor.w < 0.0 || still;
    if (gParams.historyValid != 0 && !tracked && anchor.w > 0.0)
    {
        float2 found;
        tracked = trackAnchor(anchor, previous + float2(offset), found);
        if (tracked)
        {
            found -= float2(offset);
            previous = found;
            float2 uv = (found + frame.prevJitter) / float2(frame.prevInternalExtent);
            float2 motion = uv * float2(frame.extent) - (float2(pixel) + 0.5 + frame.jitter);
            gStorageTextures[gParams.motion][pixel] = float4(motion, 0.0, 0.0);
        }
    }
    float3 history = float3(0.0);
    float3 throughHistory = float3(0.0);
    float length = 0.0;
    bool fullFootprint = false;
    if (gParams.historyValid != 0)
    {
        // The foreground instance alone cannot distinguish the two sides of a refracted edge.
        // Reject other destinations, but keep unanchored taps: rare internal reflections must
        // still contribute to the estimate. Renormalize the remaining bilinear weights.
        // The history lives on the unjittered grid (§7.1), but the surface motion and the tracked
        // anchors are in the previous frame's jittered samples. Without this shift a still
        // camera resampled every frame by the jitter delta, which spread a refracted sun over
        // ±5 pixels.
        previous = still ? float2(pixel) : previous - unjitter - 0.5;
        int2 base = int2(floor(previous));
        float2 f = previous - float2(base);
        float4 sum = float4(0.0);
        float3 throughSum = float3(0.0);
        float weightSum = 0.0;
        for (uint k = 0; k < 4; ++k)
        {
            int2 i = int2(k & 1u, k >> 1u);
            int2 tap = base + i;
            if (any(tap < 0) || any(tap >= int2(frame.extent)) ||
                gStorageTexturesUint[gParams.instancesIn][tap].x != historyId)
            {
                continue;
            }
            if (anchor.w > 0.0 && !still)
            {
                float previousId = gStorageTextures[gParams.anchorIn][tap].w;
                if (previousId != 0.0 && previousId != anchor.w)
                {
                    continue;
                }
            }
            float w = (i.x == 0 ? 1.0 - f.x : f.x) * (i.y == 0 ? 1.0 - f.y : f.y);
            // For surface anchors interpolate sample sums, not means. Checkerboard
            // holes have zero samples. Keep the original bilinear weights behind glass.
            float4 h = gStorageTextures[gParams.historyIn][tap];
            sum += float4(h.rgb * (anchor.w < 0.0 ? h.a : 1.0), h.a) * w;
            throughSum += grid ? gStorageTextures[gParams.throughIn][tap].rgb * ((anchor.w < 0.0 ? h.a : 1.0) * w)
                               : float3(0.0);
            weightSum += w;
        }
        if (weightSum > 0.1 && sum.a > 0.0)
        {
            fullFootprint = weightSum > 0.99;
            // Pre-exposed with the previous frame's exposure.
            history = sum.rgb / (anchor.w < 0.0 ? sum.a : weightSum) * frame.exposureRatio;
            throughHistory = throughSum / (anchor.w < 0.0 ? sum.a : weightSum);
            length = sum.a / weightSum;
        }
    }
    // Alpha 0: the resolve traced no sample here (half rate). The history stands in for it, or
    // without one the spatial pass fills the pixel from its traced neighbors.
    bool sampled = current.a > 0.0;
    float3 filtered = history;
    if (sampled)
    {
        float smooth = (frame.flags & kFrameLightingGrid) != 0 ? kGridSmoothHistory : kTrackedSmoothHistory;
        float cap = lerp(tracked ? smooth : kSmoothHistory, kRoughHistory, rough);
        if (!tracked && anchor.w > 0.0)
        {
            // Surface motion is only a guess. Keep kGuessedHistory frames on a continuous
            // footprint, two at an edge; even a rough path behind this delta surface must not
            // trail for 32.
            cap = fullFootprint ? kGuessedHistory : kSmoothHistory;
        }
        cap = still ? max(cap, kStillHistory) : cap;
        length = (frame.flags & kFrameLampsSwitched) != 0 ? min(length, kSwitchedHistory) : length;
        length = min(length + 1.0, cap);
        float newest = 1.0 / length;
        if (grid && roughness < kSpatialRoughness)
        {
            // A lamp in a curved wall fills a block of pixels with the one sample that hits it (PixelSamples).
            float now = newest * sampleWeight(current.rgb);
            newest = now / (now + (1.0 - newest) * sampleWeight(history));
        }
        filtered = lerp(history, current.rgb, newest);
    }
    if (grid)
    {
        // Averaged like the layer: a pixel at an edge shows the opaque image in some frames and light of its own in
        // the others.
        float3 through = gStorageTextures[gParams.through][pixel].rgb;
        gStorageTextures[gParams.throughOut][pixel] =
            float4(sampled ? lerp(throughHistory, through, 1.0 / length) : throughHistory, 0.0);
    }
    // The spatial pass reads the filtered value from historyOut.
    gStorageTextures[gParams.historyOut][pixel] = float4(filtered, length);
    float reactive = gStorageTextures[gParams.reactive][pixel].x;
    if (!tracked && (frame.flags & kFrameIndirectLighting) != 0)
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
        return float4(h.rgb * (clamped ? gParams.gain[gParams.frame.instances[instance].historyId] : 1.0),
                      h.a > 0.0 ? 1.0 : 0.0);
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

// The anchor distance between adjacent pixels of a smooth refraction at `pixel`: the smaller of
// the axis neighbors' on the same anchored object, or 0 where it has none.
float anchorFootprint(int2 pixel, float4 anchor, uint2 extent)
{
    float footprint = 1e30;
    for (uint k = 0; k < 4; ++k)
    {
        int2 tap = pixel + int2(k == 0 ? -1 : k == 1 ? 1 : 0, k == 2 ? -1 : k == 3 ? 1 : 0);
        if (any(tap < 0) || any(tap >= int2(extent)))
        {
            continue;
        }
        float4 a = gStorageTextures[gParams.anchorOut][tap];
        footprint = a.w == anchor.w ? min(footprint, length(a.xyz - anchor.xyz)) : footprint;
    }
    return footprint < 1e30 ? footprint : 0.0;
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
    // The last step adds the reflection back, outside the refraction's wide filter, unless the temporal pass
    // took it in.
    float4 anchor = gStorageTextures[gParams.anchorOut][pixel];
    float4 reflection = gParams.step == 4 && !holdsReflection(frame, anchor.w)
                            ? float4(tracedReflection(pixel, instance, frame.extent), 0.0)
                            : float4(0.0);
    // Smooth glass shows a sharp refraction: filter it only along its anchors. A refraction of the
    // sky carries no noise to filter; a filter over its Fresnel falloff and total-internal-
    // reflection edges only blurred the image (the glass furnace and TIR gates).
    float footprint = guide.w < kSpatialRoughness && anchor.w > 0.0 && anchor.w != kSkyAnchor
                          ? anchorFootprint(int2(pixel), anchor, frame.extent)
                          : 0.0;
    // Neither traced nor known before, as at the edge of what the glass shows: any neighbor on the glass is better
    // than black.
    bool empty = center.a <= 0.0 && (frame.flags & kFrameLightingGrid) != 0;
    footprint = empty ? 0.0 : footprint;
    if (guide.w < kSpatialRoughness * float(min(gParams.step, 2u)) && footprint <= 0.0 && !empty)
    {
        gStorageTextures[target][pixel] = center + reflection;
        return;
    }
    // Spread the same nine taps farther on the last pass. The first two passes
    // already cover +/-3 pixels, so a stride of six leaves no gaps. Glass rough
    // enough for all three passes uses a flat kernel on each of them.
    bool wide = guide.w >= 2.0 * kSpatialRoughness;
    int stride = gParams.step == 4 ? 6 : int(gParams.step);
    float4 sum = float4(0.0);
    float weightSum = 0.0;
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            int2 tap = int2(pixel) + int2(x, y) * stride;
            if (any(tap < 0) || any(tap >= int2(frame.extent)) ||
                gStorageTexturesUint[gParams.visibility][tap].x != instance)
            {
                continue;
            }
            float kernel = wide ? 1.0 : (x == 0 ? 0.5 : 0.25) * (y == 0 ? 0.5 : 0.25);
            float4 tapGuide = gStorageTextures[gParams.guide][tap];
            float3 normal = tapGuide.xyz;
            // Pixels with neither a sample nor a history (alpha 0) take no part.
            float4 value = spatialSource(tap, instance);
            // Path roughness edges: smooth glass keeps its sharp refractions beside rough ones.
            float w = kernel * value.a * pow(saturate(dot(normal, guide.xyz)), kNormalPower) *
                      saturate(1.0 - abs(tapGuide.w - guide.w) / kRoughnessEdge);
            if ((frame.flags & kFrameLightingGrid) != 0)
            {
                // What shows the opaque image leaves its light out.
                float3 apart =
                    gStorageTextures[gParams.throughOut][tap].rgb - gStorageTextures[gParams.throughOut][pixel].rgb;
                w *= guide.w < kSpatialRoughness ? sampleWeight(value.rgb) : 1.0;
                w *= saturate(1.0 - kThroughEdge * max(abs(apart.x), max(abs(apart.y), abs(apart.z))));
            }
            if (footprint > 0.0)
            {
                // Same anchored object, and the anchor about where a continuous image puts it.
                float4 a = gStorageTextures[gParams.anchorOut][tap];
                float expected = kAnchorSpread * footprint * float(stride) * length(float2(x, y));
                float d = length(a.xyz - anchor.xyz);
                w *= a.w == anchor.w ? exp(-(d * d) / max(expected * expected, 1e-12)) : 0.0;
                float l0 = luminance(center.rgb);
                float l1 = luminance(value.rgb);
                float delta = (l0 - l1) / max(l0 + l1, 1e-5);
                w *= saturate((kSmoothLuminanceEdge - abs(delta)) * 5.0);
            }
            // Compare only the prefiltered refractions. Raw sun samples are too
            // noisy to guide the filter, and the reflection stays separate.
            if (gParams.step == 4 && center.a > 0.0)
            {
                float a = luminance(center.rgb);
                float b = luminance(value.rgb);
                float delta = (a - b) / max(a + b, 1e-5);
                w /= 1.0 + 8.0 * delta * delta;
            }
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
