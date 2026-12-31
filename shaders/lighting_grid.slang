// SPDX-License-Identifier: Apache-2.0
// The lighting grid (docs/rendering.md §6.4): lighting_inputs picks the lit pixel of every block of the frame, which
// resolve then shades again for the grid; glass_gather and specular_gather collect the samples of single pixels
// (common/pixel_samples.slang), and translucent_upsample spreads the refracting layer over the frame. dn_compose
// (denoise_filter.slang) does so for the opaque light.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/denoise.slang";
import "common/geometry.slang";
import "common/pixel_samples.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<LightingInputsParams> gInputs;
[[vk::push_constant]] ConstantBuffer<GlassGatherParams> gGather;
[[vk::push_constant]] ConstantBuffer<SpecularGatherParams> gSpecular;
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

static const float kGlassPrior = 2.0; // What the grid's filtered layer counts for, in samples.
static const float kClearRoughness = 0.1; // Of glass, below which it shows single pixels.
static const float kPanePrior = 512.0; // The same where the glass is sliding().

// Whether `instance` shows at `q` (lit pixels) what lies behind it neither magnified nor bent, as a flat pane does: 1,
// down to 0 where the scale is off by half. `place`: TranslucentResolveParams::place.
float flatness(uint litVisibility, uint place, uint instance, int2 q, int2 last, float divisor)
{
    float2 bent = float2(1.0);
    for (uint axis = 0; axis < 2; ++axis)
    {
        int2 along = axis == 0 ? int2(1, 0) : int2(0, 1);
        int2 a = max(q - along, int2(0));
        int2 b = min(q + along, last);
        a = gStorageTexturesUint[litVisibility][a].x == instance ? a : q;
        b = gStorageTexturesUint[litVisibility][b].x == instance ? b : q;
        float2 from = gStorageTextures[place][a].xy;
        float2 to = gStorageTextures[place][b].xy;
        if (any(a != b) && from.x >= 0.0 && to.x >= 0.0)
        {
            float2 off = abs((to - from) / divisor - float2(b - a)) / float(b[axis] - a[axis]);
            bent[axis] = max(off.x, off.y);
        }
    }
    return saturate(1.0 - 2.0 * max(bent.x, bent.y));
}

// How far a pane of that flatness moves over what it shows. The frame has that in full detail, and samples of the
// frames before drew it out into streaks. A curved glass shows it by a few pixels, which only samples make smooth.
float sliding(float flatness, float2 motion)
{
    return flatness * smoothstep(0.1, 1.0, length(motion)); // Pixels a frame.
}

[shader("compute")]
[numthreads(8, 8, 1)]
void glassGatherMain(uint3 id : SV_DispatchThreadID)
{
    GlassGatherParams p = gGather;
    FrameConstants* frame = p.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent))
    {
        return;
    }
    uint instance = gStorageTexturesUint[p.visibility][pixel].x;
    if (instance == kInvalidInstance)
    {
        holdSamples(frame, p.samplesIn, p.samples, pixel, p.historyValid != 0);
        return;
    }
    float2 motion = gStorageTextures[p.motion][pixel].xy;
    PixelSamples s = keptSamples(frame, p.samplesIn, pixel, instance, motion, p.historyValid != 0);
    uint2 lit = pixel / p.divisor;
    int2 last = int2((frame.extent + p.divisor - 1) / p.divisor) - 1;
    s.count *= 1.0 - sliding(flatness(p.litVisibility, p.place, instance, int2(lit), last, float(p.divisor)), motion);
    float4 traced = gStorageTextures[p.layer][lit];
    if (traced.a == kMovingAlpha)
    {
        s.count = min(s.count, kSwitchedSamples);
    }
    if (traced.a > 0.0 && all(lit * p.divisor + p.pick == pixel))
    {
        float3 light = traced.rgb + gStorageTextures[p.reflection][lit].rgb;
        float2 place = gStorageTextures[p.place][lit].xy;
        if (place.x >= 0.0)
        {
            light += gStorageTextures[p.through][lit].rgb * gStorageTextures[p.radiance][uint2(place)].rgb *
                     frame.exposure;
        }
        addSample(s, light);
    }
    storeSamples(p.samples, pixel, s);
}

// The same for what smooth opaque surfaces reflect, demodulated; of metals, with their direct light.
[shader("compute")]
[numthreads(8, 8, 1)]
void specularGatherMain(uint3 id : SV_DispatchThreadID)
{
    SpecularGatherParams p = gSpecular;
    FrameConstants* frame = p.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent))
    {
        return;
    }
    uint instance = gStorageTexturesUint[p.visibility][pixel].x;
    uint kind = instance == kInvalidInstance
                    ? kSampledNothing
                    : sampledKind(frame.extent, p.normal, p.visibility, pixel, gStorageTextures[p.normal][pixel]);
    if (kind == kSampledNothing)
    {
        holdSamples(frame, p.samplesIn, p.samples, pixel, p.historyValid != 0);
        return;
    }
    uint2 lit = pixel / p.divisor;
    // The samples of a mirror go with its image, which slides over it.
    bool image = showsImage(p.diffuseAlbedo, p.specularAlbedo, pixel, gStorageTextures[p.normal][pixel].w);
    float2 motion = image ? gStorageTextures[p.litMotion][lit].xy * float(p.divisor)
                          : gStorageTextures[p.motion][pixel].xy;
    PixelSamples s = keptSamples(frame, p.samplesIn, pixel, instance, motion, p.historyValid != 0);
    if (any(unpackAges(gStorageTextures[p.dynamic][lit].x) > 0))
    {
        s.count = min(s.count, kSwitchedSamples);
    }
    if (all(lit * p.divisor + p.pick == pixel))
    {
        float3 diffuseAlbedo = gStorageTextures[p.diffuseAlbedo][pixel].rgb;
        float3 specularAlbedo = gStorageTextures[p.specularAlbedo][pixel].rgb;
        float3 light;
        if (kind == kSampledLight)
        {
            float3 indirect = gStorageTextures[p.filtered.diffuse][lit].rgb * diffuseAlbedo +
                              gStorageTextures[p.filtered.specular][lit].rgb * specularAlbedo;
            light = indirect / (diffuseAlbedo + specularAlbedo) + gStorageTextures[p.filtered.direct][lit].rgb;
        }
        else
        {
            light = gStorageTextures[p.specular][lit].rgb;
            light += samplesDirect(diffuseAlbedo, specularAlbedo) ? gStorageTextures[p.direct][lit].rgb : float3(0.0);
        }
        addSample(s, light);
    }
    storeSamples(p.samples, pixel, s);
}

// Pixels of the image per pixel of the glass, past which two places are of two images.
static const float kPlaceEdge = 24.0;
static const uint kPlaceTaps = 3; // Per axis, over what a pixel shows of the opaque image.

// The opaque image about `place`, over the area that one pixel of the glass shows: `right` and `down` are the steps to
// what the next pixels show. A curved glass shows much of the image in a few pixels, and one sample of it glittered.
float3 opaqueAbout(TranslucentUpsampleParams p, float2 place, float2 right, float2 down)
{
    float2 last = float2(p.frame.extent) - 1.0;
    float3 sum = float3(0.0);
    float weights = 0.0;
    for (uint i = 0; i < kPlaceTaps * kPlaceTaps; ++i)
    {
        float2 at = (float2(i % kPlaceTaps, i / kPlaceTaps) + 0.5) / float(kPlaceTaps) - 0.5;
        float3 c = gStorageTextures[p.radiance][uint2(clamp(place + right * at.x + down * at.y, 0.0, last))].rgb;
        // The few pixels of a lamp among the taps would come and go.
        float w = 1.0 / (1.0 + luminance(c) * p.frame.exposure);
        sum += c * w;
        weights += w;
    }
    return sum / weights;
}

// What the glass at `at` (lit pixels) shows of the opaque image: the places of the lit pixels around it that belong to
// one image, continued to `at`, in the frame's full detail.
float3 seenThrough(TranslucentUpsampleParams p, uint instance, float2 at)
{
    int2 last = int2(p.lighting.extent) - 1;
    int2 middle = int2(round(at));
    float2 places[9];
    float3 through = float3(0.0);
    float weights = 0.0;
    float best = 0.0;
    uint nearest = 0;
    for (uint i = 0; i < 9; ++i)
    {
        int2 q = middle + int2(int(i % 3), int(i / 3)) - 1;
        places[i] = float2(-1.0);
        if (any(q < 0) || any(q > last) || gStorageTexturesUint[p.litVisibility][q].x != instance)
        {
            continue;
        }
        places[i] = gStorageTextures[p.place][q].xy;
        float2 tent = max(1.0 - abs(float2(q) - at), float2(1e-2));
        float w = tent.x * tent.y;
        through += gStorageTextures[p.through][q].rgb * w;
        weights += w;
        if (places[i].x >= 0.0 && w > best)
        {
            best = w;
            nearest = i;
        }
    }
    if (best <= 0.0)
    {
        return float3(0.0);
    }
    // The step from one lit pixel's place to the next one's: the shorter one of each axis, as the longer may cross an
    // edge of the image.
    float2 steps[2] = { float2(0.0), float2(0.0) };
    for (uint axis = 0; axis < 2; ++axis)
    {
        float shortest = kPlaceEdge * float(p.divisor);
        uint along = axis == 0 ? nearest % 3 : nearest / 3;
        int stride = axis == 0 ? 1 : 3;
        for (int side = -1; side <= 1; side += 2)
        {
            int other = int(along) + side;
            uint k = uint(int(nearest) + side * stride);
            if (other >= 0 && other <= 2 && places[k].x >= 0.0)
            {
                float2 step = (places[k] - places[nearest]) * float(side);
                if (length(step) < shortest)
                {
                    shortest = length(step);
                    steps[axis] = step;
                }
            }
        }
    }
    float2 offset = at - float2(middle + int2(int(nearest % 3), int(nearest / 3)) - 1);
    float2 place = places[nearest] + steps[0] * offset.x + steps[1] * offset.y;
    float inverse = 1.0 / float(p.divisor);
    return through / weights * opaqueAbout(p, place, steps[0] * inverse, steps[1] * inverse);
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
    float2 motion = gStorageTextures[p.litMotion][nearest].xy * float(p.divisor);
    float4 filtered = sum / weights + float4(seenThrough(p, instance, at) * frame.exposure, 0.0);
    float flat = flatness(p.litVisibility, p.place, instance, int2(nearest), last, float(p.divisor));
    float prior = lerp(kGlassPrior, kPanePrior, sliding(flat, motion));
    float3 light = withSamples(frame, p.samples, id.xy, instance, filtered.rgb, prior).rgb;
    // A sliding pane shows the frame's own detail, and frosted glass has been filtered (translucent_denoise.slang).
    bool clear = frame.materials[frame.instances[instance].material].roughness < kClearRoughness;
    light = clear && prior < 2.0 * kGlassPrior ? smoothSamples(frame, p.samples, id.xy, instance, light) : light;
    // A curved glass breaks a lamp up into dots; behind a flat pane it is whole, and got a halo of the wide reach.
    light = withOutliers(frame, p.samples, id.xy, instance, light, lerp(kGainReach, kPaneGainReach, flat));
    gStorageTextures[p.layer][id.xy] = float4(light, filtered.a);
    gStorageTextures[p.motion][id.xy] = float4(motion, 0.0, 0.0);
    // Where the frame of the window hid what shows here now, TAAU would draw that frame out over the glass.
    int2 there = int2(floor(previousPixel(frame, id.xy, motion) - (frame.jitter - frame.prevJitter)));
    if (all(there >= 0) && all(there < int2(frame.extent)) && any(abs(there - int2(id.xy)) > 0))
    {
        PixelSamples old = loadSamples(p.samplesIn, uint2(there));
        bool hidden = old.count <= 0.0 || old.instance != (frame.instances[instance].historyId & kInstanceMask);
        reactive = hidden ? weights : reactive;
    }
    float before = gStorageTextures[p.reactive][id.xy].x;
    gStorageTextures[p.reactive][id.xy] = float4(max(before, reactive / weights));
}
