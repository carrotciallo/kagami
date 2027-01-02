// SPDX-License-Identifier: Apache-2.0
// Around the network that reconstructs the frame (docs/rendering.md §7.5):
//   inputs   what every one reads: pre-exposed colour, depth, motion with that of the sky
//   guides   what Open Image Denoise reads instead: the light without the albedo, and the surfaces that show
//   output   its result as scene radiance, or this frame's nearest samples if it did not run

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/gbuffer.slang";
import "common/geometry.slang";
import "common/history.slang";
import "common/random.slang";
import "common/signals.slang";
import "common/tint.slang";

[[vk::push_constant]] ConstantBuffer<NetworkParams> gParams;
[[vk::push_constant]] ConstantBuffer<NetworkGuidesParams> gGuides;

struct NetworkPixel
{
    float depth;   // NetworkParams::depth.
    float3 motion; // reprojectedMotion().
};

// `position`: GBufferSlots::position at `pixel`, `motion` that of its surface.
NetworkPixel networkPixel(FrameConstants* frame, uint2 pixel, float4 position, float3 motion)
{
    NetworkPixel p = {};
    p.motion = motion;
    if (position.w <= 0.0)
    {
        p.motion = skyMotion(frame, pixel);
        return p;
    }
    if (orthographic(frame)) // Vendor code expects the depth of a perspective view.
    {
        float zNear = -frame.frustumPlanes[4].w;
        p.depth = zNear / max(position.w, zNear);
        return p;
    }
    float4 clip = mul(frame.viewProjection, float4(position.xyz, 1.0));
    p.depth = clip.z / clip.w;
    return p;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void networkInputsMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    if (gParams.color != 0) // Frame generation alone does not read it.
    {
        float4 radiance = gStorageTextures[gParams.radiance][id.xy];
        float3 color = min(radiance.rgb * gParams.exposure, float3(6e4));
        gStorageTextures[gParams.color][id.xy] = float4(color, radiance.a);
    }

    NetworkPixel p = networkPixel(frame, id.xy, gStorageTextures[gParams.position][id.xy],
                                gStorageTextures[gParams.motion][id.xy].xyz);
    gStorageTextures[gParams.depth][id.xy] = float4(p.depth);
    gStorageTextures[gParams.networkMotion][id.xy] = float4(p.motion, 0.0);
}

// How the pixel that glass shows changes from one pixel to the next along `step`; `step` itself where that is unknown,
// as in a pane.
float2 placeStep(FrameConstants* frame, uint2 pixel, float2 place, int2 step)
{
    int2 next = int2(pixel) + step;
    next = all(next < int2(frame.extent)) ? next : max(int2(pixel) - step, int2(0));
    float2 other = gStorageTextures[gGuides.place][next].xy;
    float2 change = (other - place) * float(dot(next - int2(pixel), step));
    return other.x >= 0.0 && length(change) < kMaxPlaceStep ? change : float2(step);
}

static const float kMaxPlaceStep = 32.0; // Pixels: beyond it the neighbour shows something else.
static const float kLeastPlaceStep = 0.2; // Below it the image is so large that the glass's motion decides.

float2 reliefAt(FrameConstants* frame, uint2 pixel, float3 normal)
{
    return relief(frame, gGuides.way, frame.extent, (float2(pixel) + 0.5) / float2(frame.extent),
                  gStorageTextures[gGuides.position][pixel], normal);
}

// The network gets the light alone, as on white surfaces, and networkOutputMain gives it the albedo of the native
// pixels (tint_upscale): a network takes a faint texture under noise for noise. Where glass shows a pixel of the
// opaque image, the network gets the surface there: its albedo by the share that the glass lets through, its normal
// and depth, and the motion of its image in the glass.
[shader("compute")]
[numthreads(8, 8, 1)]
void networkGuidesMain(uint3 id : SV_DispatchThreadID)
{
    NetworkGuidesParams p = gGuides;
    FrameConstants* frame = p.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent))
    {
        return;
    }
    float4 normal = gStorageTextures[p.normal][pixel];
    // What shines goes into the tint too: the network would spread a lamp a thousand times as bright as the wall
    // behind it over its edge.
    float exposed = p.exposure / frame.exposure; // The signals have the exposure of the frame.
    float3 own = shineTint(gStorageTextures[p.emission][pixel] * float4(float3(exposed), 1.0));
    float3 diffuse = gStorageTextures[p.diffuseAlbedo][pixel].rgb;
    float4 specularRough = gStorageTextures[p.specularAlbedo][pixel];
    float2 facingLight = reliefAt(frame, pixel, normal.xyz);
    float3 mirrored = float3(0.0); // Share of the light that glass reflects.
    float3 ownOfGlass = float3(0.0);
    float3 share = mirrorShare(p.mirror, pixel); // Of its surface.
    bool toon = gStorageTextures[p.emission][pixel].a > 0.0;
    bool glass = p.visibility != kNoSignal && gStorageTexturesUint[p.visibility][pixel].x != kInvalidInstance;
    if (glass)
    {
        float4 through = gStorageTextures[p.through][pixel];
        float4 place = gStorageTextures[p.place][pixel];
        float2 glassMotion = gStorageTextures[p.glassMotion][pixel].xy;
        NetworkPixel v;
        if (place.x >= 0.0 && place.w > 0.0)
        {
            uint2 at = uint2(place.xy);
            toon = gStorageTextures[p.emission][at].a > 0.0;
            share = mirrorShare(p.mirror, at);
            normal = gStorageTextures[p.normal][at];
            own = through.rgb * shineTint(gStorageTextures[p.emission][at] * float4(float3(exposed), 1.0));
            facingLight = reliefAt(frame, at, normal.xyz);
            diffuse = through.rgb * gStorageTextures[p.diffuseAlbedo][at].rgb;
            specularRough = gStorageTextures[p.specularAlbedo][at];
            specularRough.rgb *= through.rgb;
            mirrored = float3(through.a);
            v = networkPixel(frame, at, gStorageTextures[p.position][at], gStorageTextures[p.motion][at].xyz);
            // The glass takes its image along, and what it shows moves within that by as much as the motions differ.
            float2 dx = placeStep(frame, pixel, place.xy, int2(1, 0));
            float2 dy = placeStep(frame, pixel, place.xy, int2(0, 1));
            float2 apart = v.motion.xy - glassMotion;
            float2 t = float2(dot(dx, apart), dot(dy, apart)); // Least squares, damped.
            float a = dot(dx, dx) + kLeastPlaceStep * kLeastPlaceStep;
            float b = dot(dx, dy);
            float c = dot(dy, dy) + kLeastPlaceStep * kLeastPlaceStep;
            v.motion.xy = glassMotion + float2(c * t.x - b * t.y, a * t.y - b * t.x) / (a * c - b * b);
        }
        else // Rough glass shows its own surface.
        {
            normal = gStorageTextures[p.guide][pixel];
            own = float3(0.0);
            share = float3(1.0);
            diffuse = through.rgb;
            facingLight = float2(1.0);
            specularRough = float4(0.0);
            mirrored = float3(through.a);
            float2 raster = float2(pixel) + 0.5;
            float3 position = cameraRayOrigin(frame, raster) + cameraRay(frame, raster) * place.z;
            float depthChange = reprojectedMotion(frame, pixel, position, position).z; // Of glass at rest.
            v = networkPixel(frame, pixel, float4(position, place.z), float3(glassMotion, depthChange));
        }
        ownOfGlass = shineTint(gStorageTextures[p.mirrored][pixel] * float4(float3(exposed), 0.0));
        gStorageTextures[p.depth][pixel] = float4(v.depth);
        gStorageTextures[p.networkMotion][pixel] = float4(v.motion, 0.0);
    }
    else if (p.image != kNoSignal && gStorageTextures[p.specular][pixel].a > 0.0)
    {
        // A mirror shows an image, which moves unlike the mirror. Its albedo in the tint gained nothing.
        float4 image = gStorageTextures[p.image][pixel];
        float2 raster = float2(pixel) + 0.5;
        float3 position = cameraRayOrigin(frame, raster) + cameraRay(frame, raster) * image.w;
        NetworkPixel v = networkPixel(frame, pixel, float4(position, image.w), image.xyz);
        gStorageTextures[p.depth][pixel] = float4(v.depth);
        gStorageTextures[p.networkMotion][pixel] = float4(v.motion, 0.0);
    }
    diffuse *= facingLight.x * share;
    own = own * share + ownOfGlass;
    float3 specular = specularRough.rgb * lerp(1.0, facingLight.y, specularRough.a) * share + mirrored;
    float4 color = gStorageTextures[p.color][pixel];
    // Fog, and what blends over the surface.
    float kept = color.a * (1.0 - (p.blended != kNoSignal ? gStorageTextures[p.blended][pixel].a : 0.0));
    own *= kept;
    specular *= kept;
    diffuse = diffuse * kept + kBlendedTint * (1.0 - kept);
    float3 tint = clamp(diffuse + specular + own, float3(kLeastTint), float3(6e4));
    diffuse /= tint;
    specular /= tint;
    gStorageTextures[p.color][pixel] = float4(min(color.rgb / tint, float3(6e4)), 1.0);
    float counts = glass ? gStorageTextures[p.mirrored][pixel].a : 1.0;
    gStorageTextures[p.tint][pixel] = float4(tint, toon ? -counts : counts);
    gStorageTextures[p.outNormal][pixel] = normal;
    gStorageTextures[p.outDiffuseAlbedo][pixel] = float4(diffuse, 1.0);
    // Dark stone owes much of its light to its reflections too, but those are as steady as other light.
    float stone = smoothstep(0.4, 0.6, normal.w) * (1.0 - smoothstep(0.1, 0.2, luminance(specularRough.rgb)));
    float shiny = glass ? 1.0 : smoothstep(0.2, 0.6, 1.0 - luminance(diffuse)) * (1.0 - stone);
    gStorageTextures[p.outSpecularAlbedo][pixel] = float4(specular, toon ? -1.0 : shiny);
}

static const float kSteadyFrames = 16.0;
static const float kMostSteadyFrames = 48.0; // Where the light wavers the most, beside glass, metal and lamps.
static const float kFollowFrames = 2.0;      // Where the light itself changes.
// Of the light: as much as the steady one may lag behind what its neighbourhood shows now.
static const float kSteadySlack = 0.15;
// Of the light around: what the blotches of the network change by, and what only a shadow or a lamp does. To both comes
// a multiple of what it wavers by, up to a limit.
static const float kLeastChange = 0.06;
static const float kMostChange = 0.18;
static const float kOfWavering = 3.0;
static const float kLimitOfWavering = 0.3;
static const float kMatteLimit = 0.08; // On rough surfaces.
// The network wavers to both sides of the steady light, and light that changes stays on one: the mean of the signed
// differences over the mean of their sizes.
static const float kLeastOneSided = 0.5;
static const float kMostOneSided = 0.9;
static const float kLeastDrift = 0.004;
// Glass, metal and lamps waver for longer on one side, and hardly show shadows. But in a moving view, by pixels per
// frame, reflections move unlike surfaces.
static const float2 kStillMotion = float2(0.1, 1.0);

struct SteadyState
{
    float frames;   // Up to kSteadyFrames - 1.
    float wavering; // By how much of itself the light differs from the steady one, 0 to 1.
    float drift;    // The same with its sign, -1 to 1.
};

// As an f16, exactly, from 16 x 30 x 128 codes. `dither`, 0 to 1, lets the means move by less than a step.
float packSteady(SteadyState s, float2 dither)
{
    uint wavering = min(uint(sqrt(saturate(s.wavering)) * 29.0 + dither.x), 29u);
    uint drift = min(uint(64.0 + sign(s.drift) * sqrt(saturate(abs(s.drift))) * 63.0 + dither.y), 127u);
    uint code = uint(s.frames) + 16u * (wavering + 30u * drift);
    return unpackHalfPair(code < 30720u ? code + 1024u : code - 30720u + 0x8400u).x;
}

SteadyState unpackSteady(float packed)
{
    uint bits = packHalfPair(float2(packed, 0.0)) & 0xFFFFu;
    SteadyState s = {};
    if ((bits & 0x7FFFu) < 1024u) // Nothing has been written.
    {
        return s;
    }
    uint code = bits < 0x8000u ? bits - 1024u : bits - 0x8400u + 30720u;
    s.frames = float(code % 16u);
    float wavering = float(code / 16u % 30u) / 29.0;
    float drift = (float(code / 480u) - 64.0) / 63.0;
    s.wavering = wavering * wavering;
    s.drift = drift * abs(drift);
    return s;
}

// The network's own result wavers by some percent from frame to frame, in blotches on smooth walls and along edges.
[shader("compute")]
[numthreads(8, 8, 1)]
void networkSteadyMain(uint3 id : SV_DispatchThreadID)
{
    uint2 size;
    gStorageTextures[gParams.steadyOut].GetDimensions(size.x, size.y);
    if (any(id.xy >= size))
    {
        return;
    }
    // Failed reconstruction leaves the result undefined. Clear both light and packed history.
    if (gParams.upscaled == 0)
    {
        gStorageTextures[gParams.steadyOut][id.xy] = float4(0.0);
        return;
    }
    FrameConstants* frame = gParams.frame;
    Texture2D<float4> result = gSampledTextures[gParams.result];
    float3 now = result.Load(int3(id.xy, 0)).rgb;
    float3 lowest = now;
    float3 highest = now;
    for (int i = 0; i < 9; ++i)
    {
        int2 p = clamp(int2(id.xy) + int2(i % 3, i / 3) - 1, int2(0), int2(size) - 1);
        float3 c = result.Load(int3(p, 0)).rgb;
        lowest = min(lowest, c);
        highest = max(highest, c);
    }
    // The nearest surface around moves the edge.
    float2 q = (float2(id.xy) + 0.5) * float2(frame.extent) / float2(size);
    int2 nearest = int2(floor(q - frame.jitter));
    float closest = -1.0;
    float shiny = 0.0;
    float reactive = 0.0;
    float2 motion = float2(0.0);
    bool toon = false; // The pixel.
    float3 toonLowest = float3(1e30);
    float3 toonHighest = float3(0.0);
    for (int i = 0; i < 9; ++i)
    {
        int2 p = clamp(nearest + int2(i % 3, i / 3) - 1, int2(0), int2(frame.extent) - 1);
        float depth = gStorageTextures[gParams.depth][p].x;
        float shines = gSampledTextures[gParams.shiny].Load(int3(p, 0)).a;
        shiny = max(shiny, shines);
        if (shines < 0.0)
        {
            float3 c = gStorageTextures[gParams.color][p].rgb;
            toonLowest = min(toonLowest, c);
            toonHighest = max(toonHighest, c);
            toon = toon || i == 4;
        }
        reactive = max(reactive, gStorageTextures[gParams.reactive][p].x);
        if (depth > closest)
        {
            closest = depth;
            motion = gStorageTextures[gParams.networkMotion][p].xy;
        }
    }
    if (toon) // Its key light has no noise, and the network darkens it in front of black.
    {
        now = clamp(now, toonLowest, toonHighest);
        lowest = clamp(lowest, toonLowest, toonHighest);
        highest = clamp(highest, toonLowest, toonHighest);
    }
    float2 previous = (q + motion) / float2(frame.extent) * float2(size);
    SteadyState state = {};
    float most = kSteadyFrames;
    float3 steady = now;
    if (gParams.steadyValid != 0 && all(previous >= 0.0) && all(previous < float2(size)))
    {
        // Over 5x5 pixels, as edges waver too.
        float3 around = float3(0.0);
        float3 aroundBefore = float3(0.0);
        for (int i = 0; i < 4; ++i)
        {
            float2 corner = 3.0 * float2(i & 1, i >> 1) - 1.5;
            around += historyTap(gParams.result, frame.clampSampler, (float2(id.xy) + 0.5 + corner) / float2(size));
            aroundBefore += historyTap(gParams.steadyIn, frame.clampSampler, (previous + corner) / float2(size));
        }
        float change = (luminance(around) - luminance(aroundBefore)) /
                       max(max(luminance(around), luminance(aroundBefore)), 1e-6);
        state = unpackSteady(gSampledTextures[gParams.steadyIn].Load(int3(int2(previous), 0)).a);
        state.drift = lerp(state.drift, change, 1.0 / 6.0);
        state.wavering = lerp(state.wavering, min(abs(change), 2.0 * state.wavering + kLeastChange), 1.0 / 24.0);
        float oneSided = smoothstep(kLeastOneSided, kMostOneSided, abs(state.drift) / (state.wavering + kLeastDrift));
        float moved = length(motion) * float(frame.nativeExtent.x) / float(frame.extent.x);
        oneSided *= 1.0 - shiny * (1.0 - smoothstep(kStillMotion.x, kStillMotion.y, moved));
        oneSided = max(oneSided, smoothstep(0.0, 0.1, reactive)); // Such as what waves reflect.
        float allowed = (1.0 - oneSided) * min(kOfWavering * state.wavering, lerp(kMatteLimit, kLimitOfWavering, shiny));
        float usual = lerp(kSteadyFrames, kMostSteadyFrames, shiny * saturate(allowed / 0.15));
        most = lerp(usual, kFollowFrames, oneSided);
        if (gParams.distance != kNoSignal)
        {
            int2 native = int2(float2(id.xy) * float2(frame.nativeExtent) / float2(size) + 0.5);
            float3 own = gStorageTextures[gParams.nativeMotion][native].xyz;
            if (uncovered(gParams.distance, gParams.distanceBefore, native, int2(float2(native) + 0.5 + own.xy),
                          int2(frame.nativeExtent), own))
            {
                state = {};
            }
        }
        state.frames *= 1.0 - smoothstep(kLeastChange + allowed, kMostChange + allowed, abs(change));
        float slack = kSteadySlack + allowed;
        steady = clamp(catmullRom(gParams.steadyIn, frame.clampSampler, previous, float2(size)),
                       lowest * (1.0 - slack), highest * (1.0 + slack));
    }
    // Counted up to kSteadyFrames, the history is as long as it may get.
    float frames = state.frames + 1.0;
    frames = frames < kSteadyFrames ? min(frames, most) : most;
    steady = lerp(steady, now, 1.0 / frames);
    state.frames = min(frames, kSteadyFrames - 1.0);
    Random random = Random(id.xy, frame.frameIndex, kRandomNetworkSteady);
    gStorageTextures[gParams.steadyOut][id.xy] =
        all(isfinite(steady)) ? float4(steady, packSteady(state, random.next2())) : float4(0.0);
}

// The light at a native pixel. Without the albedo it is so smooth that the network need not work at the native extent.
float3 networkLight(FrameConstants* frame, uint2 pixel)
{
    float2 uv = (float2(pixel) + 0.5) / float2(frame.nativeExtent);
    return gSampledTextures[gParams.result].SampleLevel(gSamplers[frame.clampSampler], uv, 0.0).rgb;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void networkOutputMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.nativeExtent))
    {
        return;
    }
    float3 color;
    if (gParams.upscaled != 0)
    {
        color = gParams.tint != kNoSignal ? networkLight(frame, id.xy) : gStorageTextures[gParams.result][id.xy].rgb;
    }
    else
    {
        float2 q = (float2(id.xy) + 0.5) * float2(frame.extent) / float2(frame.nativeExtent);
        int2 nearest = clamp(int2(floor(q - frame.jitter)), int2(0), int2(frame.extent) - 1);
        color = gStorageTextures[gParams.color][nearest].rgb;
    }
    float3 tint = gParams.tint != kNoSignal ? tintFromHistory(gStorageTextures[gParams.tint][id.xy].rgb)
                                                 : float3(1.0);
    gStorageTextures[gParams.output][id.xy] = float4(max(color, float3(0.0)) * tint / gParams.exposure, 1.0);
}
