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
import "common/toon.slang";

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
    float4 emissionRaw = gStorageTextures[p.emission][pixel];
    bool toon = emissionRaw.a > 0.0;
    float toonLight = kToonLight;
    if (toon && frame.toonKey != kNoToonKey)
    {
        float keyExposed =
            luminance(toonKeyAt(frame.lights[frame.toonKey], gStorageTextures[p.position][pixel].xyz).irradiance) *
            p.exposure;
        toonLight = keyExposed > 0.0 ? keyExposed * 0.08 : kToonLight;
    }
    float3 own = toon ? emissionRaw.rgb * (exposed / toonLight) : shineTint(emissionRaw * float4(float3(exposed), 1.0));
    float3 rawDiffuse = gStorageTextures[p.diffuseAlbedo][pixel].rgb;
    float3 diffuse = rawDiffuse;
    float4 specularRough = gStorageTextures[p.specularAlbedo][pixel];
    float2 facingLight = reliefAt(frame, pixel, normal.xyz);
    float3 mirrored = float3(0.0); // Share of the light that glass reflects.
    float3 ownOfGlass = float3(0.0);
    float glassShiny = 0.0;
    float glassParallax = 0.0;
    bool glassSelfMoving = false;
    float3 share = mirrorShare(p.mirror, pixel); // Of its surface.
    bool glass = p.visibility != kNoSignal && gStorageTexturesUint[p.visibility][pixel].x != kInvalidInstance;
    if (glass)
    {
        float4 guide = gStorageTextures[p.guide][pixel];
        bool curved = guide.w < 0.0;
        float4 through = gStorageTextures[p.through][pixel];
        float4 place = gStorageTextures[p.place][pixel];
        float2 glassMotion = gStorageTextures[p.glassMotion][pixel].xy;
        float2 raster = float2(pixel) + 0.5;
        float3 glassPos = cameraRayOrigin(frame, raster) + cameraRay(frame, raster) * place.z;
        float3 glassCamMotion = reprojectedMotion(frame, pixel, glassPos, glassPos);
        // Check whether the glass surface itself moves (e.g. swinging door) rather than camera motion alone.
        glassSelfMoving = any(abs(glassCamMotion.xy - glassMotion) > 0.5);
        NetworkPixel v;
        if (place.x >= 0.0 && place.w > 0.0)
        {
            uint2 at = uint2(place.xy);
            float4 atEmission = gStorageTextures[p.emission][at];
            toon = atEmission.a > 0.0;
            share = mirrorShare(p.mirror, at);
            normal = gStorageTextures[p.normal][at];
            float4 atPosition = gStorageTextures[p.position][at];
            if (toon && frame.toonKey != kNoToonKey)
            {
                float keyExposed =
                    luminance(toonKeyAt(frame.lights[frame.toonKey], atPosition.xyz).irradiance) * p.exposure;
                toonLight = keyExposed > 0.0 ? keyExposed * 0.08 : kToonLight;
            }
            own = through.rgb *
                  (toon ? atEmission.rgb * (exposed / toonLight) : shineTint(atEmission * float4(float3(exposed), 1.0)));
            facingLight = reliefAt(frame, at, normal.xyz);
            rawDiffuse = gStorageTextures[p.diffuseAlbedo][at].rgb;
            diffuse = through.rgb * rawDiffuse;
            specularRough = gStorageTextures[p.specularAlbedo][at];
            specularRough.rgb *= through.rgb;
            mirrored = float3(through.a);
            float3 atMotion = gStorageTextures[p.motion][at].xyz;
            // Check whether the opaque surface seen through glass moves itself (e.g. spinning ceiling fan),
            // without false positives from curved wine-glass refraction parallax while walking.
            if (atPosition.w > 0.0)
            {
                float2 atCamMotion = reprojectedMotion(frame, at, atPosition.xyz, atPosition.xyz).xy;
                glassSelfMoving = glassSelfMoving || any(abs(atCamMotion - atMotion.xy) > 0.25);
            }
            v = networkPixel(frame, at, atPosition, atMotion);
            // The glass takes its image along, and what it shows moves within that by as much as the motions differ.
            float2 dx = placeStep(frame, pixel, place.xy, int2(1, 0));
            float2 dy = placeStep(frame, pixel, place.xy, int2(0, 1));
            float2 apart = v.motion.xy - glassMotion;
            float2 t = float2(dot(dx, apart), dot(dy, apart)); // Least squares, damped.
            float a = dot(dx, dx) + kLeastPlaceStep * kLeastPlaceStep;
            float b = dot(dx, dy);
            float c = dot(dy, dy) + kLeastPlaceStep * kLeastPlaceStep;
            v.motion.xy = glassMotion + float2(c * t.x - b * t.y, a * t.y - b * t.x) / (a * c - b * b);
            // Clear panes mostly show what is behind them: only grazing rims and strong reflections act as shiny,
            // so moving objects seen through a window still trigger oneSided updates.
            glassShiny = saturate(through.a * 2.5);
        }
        else // Rough glass shows its own surface.
        {
            normal = float4(guide.xyz, max(guide.w, 0.0));
            own = float3(0.0);
            share = float3(1.0);
            diffuse = through.rgb;
            facingLight = float2(1.0);
            specularRough = float4(0.0);
            mirrored = float3(through.a);
            v = networkPixel(frame, pixel, float4(glassPos, place.z), float3(glassMotion, glassCamMotion.z));
            glassShiny = 1.0;
        }
        // For a turn about the eye the same world ray sees the same reflection and refraction. Motion at
        // the refracted endpoint belongs to another ray; its rotation must not displace the glass image.
        // On a curved reflector a small bright glint follows the surface more closely than the transmitted
        // image. Keep its subpixel coverage across frames; only flat panes use lamp parallax to reset it.
        if (!glassSelfMoving && ((!orthographic(frame) && all(frame.prevOriginDelta == 0.0)) ||
                                 (curved && any(gStorageTextures[p.mirrored][pixel].rgb > 0.0))))
        {
            v.motion.xy = glassMotion;
        }
        glassParallax = curved ? 0.0 : length(glassMotion - skyMotion(frame, pixel).xy);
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
    // light_way skips metal pixels from direct light; skip specular relief on metals to match native tintOf().
    float dielectric = smoothstep(0.005, 0.03, luminance(rawDiffuse));
    float3 specular = specularRough.rgb * lerp(1.0, facingLight.y, specularRough.a * dielectric) * share + mirrored;
    if (toon && !glass)
    {
        // Toon key light already carries the surface's base/shade albedo. Keep physical diffuse/specular
        // small relative to `own` so sharp toon bands stay in `tint` rather than stepping in OIDN's input.
        diffuse *= 0.01;
        specular *= 0.01;
    }
    float4 color = gStorageTextures[p.color][pixel];
    // Fog, and what blends over the surface.
    float4 veil = p.blended != kNoSignal ? gStorageTextures[p.blended][pixel] : float4(0.0);
    float kept = color.a * (1.0 - veil.a);
    own *= kept;
    specular *= kept;
    diffuse = diffuse * kept + kBlendedTint * (1.0 - color.a) * (1.0 - veil.a);
    // A veil over a toon outline contributes the same premultiplied light on both sides of the line.
    // Use the key's demodulation there; fog behind the veil has already lost its covered share.
    if (toon && !glass && veil.a > 0.0 && veil.a < 1.0)
    {
        own += veil.rgb * (exposed / toonLight);
    }
    else
    {
        diffuse += kBlendedTint * veil.a;
    }
    float3 tint = clamp(diffuse + specular + own, float3(kLeastTint), float3(6e4));
    if (glass && (glassSelfMoving || any(ownOfGlass > 0.0)))
    {
        // Self-moving objects seen through glass (e.g. spinning ceiling fans), swinging glass doors, and mirrored
        // lamps under motion do not follow static camera reprojection: mark them reactive so tint_upscale,
        // steady_light and taa do not trail them, while static wine glasses keep smooth temporal history.
        float lampReactive = 0.0;
        if (any(ownOfGlass > 0.0))
        {
            float lampShare = luminance(ownOfGlass * kept) / max(luminance(tint), 1e-4);
            glassShiny = max(glassShiny, smoothstep(0.02, 0.15, lampShare));
            lampReactive = smoothstep(0.02, 0.15, lampShare) * smoothstep(0.02, 0.2, glassParallax);
        }
        float glassReactive = glassSelfMoving ? 1.0 : lampReactive;
        if (glassReactive > 0.0)
        {
            float r = gStorageTextures[p.reactive][pixel].x;
            gStorageTextures[p.reactive][pixel] = float4(max(r, glassReactive), 0.0, 0.0, 0.0);
        }
    }
    diffuse /= tint;
    specular /= tint;
    gStorageTextures[p.color][pixel] = float4(min(color.rgb / tint, float3(6e4)), 1.0);
    float counts = glass ? gStorageTextures[p.mirrored][pixel].a : 1.0;
    gStorageTextures[p.tint][pixel] = float4(tint, toon ? -counts : counts);
    gStorageTextures[p.outNormal][pixel] = normal;
    gStorageTextures[p.outDiffuseAlbedo][pixel] = float4(toon && !glass ? rawDiffuse : diffuse, 1.0);
    // Dark stone owes much of its light to its reflections too, but those are as steady as other light.
    float stone = smoothstep(0.4, 0.6, normal.w) * (1.0 - smoothstep(0.1, 0.2, luminance(specularRough.rgb)));
    float shiny = glass ? glassShiny : smoothstep(0.2, 0.6, 1.0 - luminance(diffuse)) * (1.0 - stone);
    gStorageTextures[p.outSpecularAlbedo][pixel] = float4(specular, toon ? -1.0 : shiny);
}

static const float kSteadyFrames = 16.0;
static const float kGlideSteadyFrames = 16.0;  // Smoothly gliding lighting (e.g. sunrise/sunset).
static const float kWalkSteadyFrames = 24.0;   // Moving camera over matte surfaces under fixed lights.
static const float kMostSteadyFrames = 48.0;   // Where the light wavers the most, beside glass, metal and lamps.
static const float kStillSteadyFrames = 128.0; // Still pixels under fixed lights, with no one-sided drift.
static const float kStaticSteadyFrames = 128.0; // Truly static scene (no moving instances or lights).
static const float kFollowFrames = 2.0;         // Where the light itself changes.
// Of the light: as much as the steady one may lag behind what its neighbourhood shows now.
static const float kSteadySlack = 0.15;
// Of the light around: what the blotches of the network change by, and what only a shadow or a lamp does. To both comes
// a multiple of what it wavers by, up to a limit.
static const float kLeastChange = 0.06;
static const float kMostChange = 0.18;
static const float kOfWavering = 3.0;
static const float kLimitOfWavering = 0.3;
static const float kMatteLimit = 0.08; // On rough surfaces.
static const float kStillMatteLimit = 0.25;
static const float kStaticMatteLimit = 0.3;
// The network wavers to both sides of the steady light, and light that changes stays on one: the mean of the signed
// differences over the mean of their sizes.
static const float kLeastOneSided = 0.55;
static const float kMostOneSided = 0.92;
static const float kLeastDrift = 0.004;
static const float kWalkLeastDrift = 0.035;
static const float kStillLeastDrift = 0.08;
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
        // At ±1.5 the four bilinear taps miss the centre row and column. A one-pixel shadow can
        // cross a stationary floor unseen. At ±0.625 each axis weighs (5, 6, 5)/16, so a stripe
        // contributes 3/8 and an isolated centre pixel 9/64. Keep the wide taps for reflections.
        float radius = shiny > 0.0 ? 1.5 : 0.625;
        float3 around = float3(0.0);
        float3 aroundBefore = float3(0.0);
        for (int i = 0; i < 4; ++i)
        {
            float2 corner = radius * (2.0 * float2(i & 1, i >> 1) - 1.0);
            around += historyTap(gParams.result, frame.clampSampler, (float2(id.xy) + 0.5 + corner) / float2(size));
            aroundBefore += historyTap(gParams.steadyIn, frame.clampSampler, (previous + corner) / float2(size));
        }
        // The four corner footprints miss the centre row and column. Give a narrow matte shadow a
        // vote without shrinking the support of the surrounding estimate on noisy reflections.
        float3 raw = catmullRom(gParams.steadyIn, frame.clampSampler, previous, float2(size));
        around += now * (1.0 - shiny);
        aroundBefore += raw * (1.0 - shiny);
        float change = (luminance(around) - luminance(aroundBefore)) /
                       max(max(luminance(around), luminance(aroundBefore)), 1e-6);
        state = unpackSteady(gSampledTextures[gParams.steadyIn].Load(int3(int2(previous), 0)).a);
        // If any bilinear neighbour of `previous` was reactive on the previous frame (frames == 0, e.g. a moving
        // mirrored lamp), discard history here so Catmull-Rom does not leave a dark or bright crescent behind it.
        bool prevReactive = false;
        for (int i = 0; i < 4; ++i)
        {
            int2 bp = clamp(int2(floor(previous - 0.5)) + int2(i & 1, i >> 1), int2(0), int2(size) - 1);
            SteadyState bs = unpackSteady(gSampledTextures[gParams.steadyIn].Load(int3(bp, 0)).a);
            prevReactive = prevReactive || bs.frames < 0.5;
        }
        float moved = length(motion) * float(frame.nativeExtent.x) / float(frame.extent.x);
        float still = 1.0 - smoothstep(kStillMotion.x, kStillMotion.y, moved);
        bool fixedLights = gParams.steadyValid == 2u;
        bool glidingLights = gParams.steadyValid == 3u;
        bool calmLights = fixedLights || glidingLights;
        bool staticScene = fixedLights && (frame.flags & kFrameDynamicLighting) == 0;
        bool isGlassOrMirror = false;
        int2 native = int2(0);
        if (gParams.distance != kNoSignal)
        {
            native = int2(float2(id.xy) * float2(frame.nativeExtent) / float2(size) + 0.5);
            isGlassOrMirror = gSampledTextures[gParams.distance].Load(int3(native, 0)).x < 0.0;
        }
        // Clamp single-frame excursions symmetrically before updating drift and wavering so one firefly/blotch
        // frame can never outrun wavering and wipe 80 frames of history in a single frame.
        // A sustained large shadow change on a quiet surface (low wavering, > 45% for 2+ same-sign frames,
        // e.g. a spinning ceiling fan blade on a smooth ceiling) accelerates drift so cast shadows stay crisp,
        // while noisy near-lamp pixels (copper shade interior, wall sconces, glass) stay locked at 128 frames.
        bool cleanSurface = state.wavering < 0.04;
        bool sustainedShadow = fixedLights && still > 0.5 && !toon && cleanSurface && abs(change) > 0.45 &&
                               state.drift * change > 0.0 && abs(state.drift) > 0.025;
        // Behind glass/mirrors, large consistent changes on moving or reactive pixels track promptly without smearing,
        // while static curved wine glass rims keep calm rates so stochastic rim highlights do not flicker under motion.
        bool glassChange = isGlassOrMirror && !toon && reactive > 0.25 && abs(change) > 0.25 &&
                           state.drift * change > 0.0;
        float stepCap = sustainedShadow || glassChange ? 0.65
                        : (fixedLights && still > 0.5 && !toon && cleanSurface && abs(change) > 0.45)
                            ? 0.35
                            : max(2.0 * state.wavering + kLeastChange, 0.25);
        float clampedChange = clamp(change, -stepCap, stepCap);
        bool reversed = state.drift * change < 0.0 && abs(change) > kMostChange && still < 0.5 &&
                        (!calmLights || (!isGlassOrMirror && shiny > 0.25) || reactive > 0.25);
        float driftRate = sustainedShadow || glassChange ? (1.0 / 4.0)
                          : (calmLights && !toon ? lerp(1.0 / 12.0, 1.0 / 16.0, still) : (1.0 / 6.0));
        float waverRate = calmLights && !toon ? lerp(1.0 / 12.0, 1.0 / 16.0, still) : (1.0 / 24.0);
        state.drift = reversed ? 0.5 * clampedChange : lerp(state.drift, clampedChange, driftRate);
        state.wavering = lerp(state.wavering, abs(clampedChange), waverRate);
        float stillLeast = isGlassOrMirror && reactive > 0.25 ? 0.025 : kStillLeastDrift;
        float leastDrift = calmLights && !toon ? lerp(kWalkLeastDrift, stillLeast, still) : kLeastDrift;
        float oneSided = smoothstep(kLeastOneSided, kMostOneSided, abs(state.drift) / (state.wavering + leastDrift));
        oneSided *= 1.0 - (staticScene && !toon ? 1.0 : shiny) * still;
        oneSided = max(oneSided, smoothstep(0.0, 0.1, reactive)); // Such as what waves reflect.
        // During smooth sunrise/sunset (glidingLights), global illumination rises monotonically so oneSided is
        // high everywhere: keep a calm gliding window instead of collapsing to 2 frames and exposing OIDN blotches.
        float quiet = fixedLights && !toon ? still * (1.0 - oneSided)
                      : glidingLights && !toon ? still * (1.0 - smoothstep(0.0, 0.1, reactive))
                                               : 0.0;
        // Diffuse irradiance on static matte opaque walls is view-independent while walking under calm lights:
        // keep a 24-frame reprojected history instead of collapsing to 2-frame OIDN blotches on every step.
        // Never enable walkCalm on glass/mirrors where refraction parallax and occluding mullions need clipping.
        float walkCalm = calmLights && !toon && !isGlassOrMirror
                             ? (1.0 - still) * (1.0 - shiny) * (1.0 - smoothstep(0.0, 0.1, reactive)) *
                                   (glidingLights ? 1.0 : (1.0 - oneSided))
                             : 0.0;
        float matteLimit = staticScene && !toon ? lerp(0.25, kStaticMatteLimit, still)
                           : calmLights && !toon ? lerp(0.22, kStillMatteLimit, still)
                                                 : kMatteLimit;
        float allowed = (1.0 - oneSided) * min(kOfWavering * state.wavering, lerp(matteLimit, kLimitOfWavering, shiny));
        // Only reset steady history on a jump that is also one-sided (real shadow/motion/reactive change) or
        // moving opaque shiny/reactive reflections — never on single-frame noise on matte walls or static wine glasses.
        float motionJumpGate = calmLights && !toon
                                   ? (1.0 - still) * (isGlassOrMirror ? reactive : max(shiny, reactive))
                                   : (1.0 - still);
        float jump = smoothstep(kLeastChange + allowed, kMostChange + allowed, abs(change)) *
                     max(glidingLights ? 0.0 : smoothstep(0.65, 1.0, oneSided), motionJumpGate);
        // A stationary receiver can lose or regain its light without any emitter moving. Once the
        // blocker stops, the motion flag is gone too. Require both the footprint and the local box
        // to disagree with history in the same direction before overriding the still filter.
        // Skip in truly static scenes (no moving instances or lights) so dark-room fog noise stays calm.
        if (!staticScene && !isGlassOrMirror && !toon)
        {
            float beforeY = luminance(raw);
            float bound = change > 0.0 ? luminance(lowest) : luminance(highest);
            float outside = (bound - beforeY) / max(max(beforeY, bound), 1e-6);
            float evidence = min(abs(change), sign(change) * outside);
            float noise = min(state.wavering * kOfWavering, kMatteLimit);
            jump = max(jump, (1.0 - shiny) * smoothstep(kLeastChange + noise, kMostChange + noise, evidence));
        }
        quiet *= 1.0 - jump;
        walkCalm *= 1.0 - jump;
        float usual = lerp(kSteadyFrames, kMostSteadyFrames, shiny * saturate(allowed / 0.15));
        float calmTarget = staticScene ? kStaticSteadyFrames
                           : glidingLights
                               ? lerp(kStillSteadyFrames, kGlideSteadyFrames, smoothstep(0.3, 0.7, oneSided))
                               : kStillSteadyFrames;
        usual = lerp(usual, calmTarget, quiet);
        usual = lerp(usual, glidingLights ? kGlideSteadyFrames : kWalkSteadyFrames, walkCalm);
        float followTarget = reactive > 0.5 ? 1.0 : (glidingLights ? kGlideSteadyFrames : kFollowFrames);
        most = lerp(usual, followTarget, max(glidingLights ? 0.0 : oneSided, jump));
        if (prevReactive && (still < 0.5 || isGlassOrMirror))
        {
            state = {};
            quiet = 0.0;
            walkCalm = 0.0;
        }
        if (gParams.distance != kNoSignal)
        {
            float3 own = isGlassOrMirror
                             ? float3(motion * float2(frame.nativeExtent) / float2(frame.extent), 0.0)
                             : gStorageTextures[gParams.nativeMotion][native].xyz;
            if (uncovered(gParams.distance, gParams.distanceBefore, native, int2(float2(native) + 0.5 + own.xy),
                          int2(frame.nativeExtent), own))
            {
                state = {};
                quiet = 0.0;
                walkCalm = 0.0;
            }
        }
        state.frames *= 1.0 - jump;
        float slack = kSteadySlack + allowed;
        float3 clamped = clamp(raw, lowest * (1.0 - slack), highest * (1.0 + slack));
        // Quiet still pixels and walking matte pixels under calm lights keep reprojected history instead of
        // snapping to a single noisy OIDN frame's 3x3 box.
        steady = lerp(clamped, raw, max(quiet, 0.75 * walkCalm));
        // Damp only extreme freak fireflies (> 8x steady) on settled still pixels so normal 2x-4x MC tails
        // near lamps keep zero energy bias while 100x caustic spikes cannot flash.
        if (state.frames >= 4.0 && quiet > 0.5 && reactive < 0.25)
        {
            float steadyY = luminance(steady);
            float nowY = luminance(now);
            float hi = steadyY * 8.0 + 0.5;
            if (nowY > hi)
            {
                now *= hi / max(nowY, 1e-6);
            }
        }
        if (isGlassOrMirror && reactive > 0.5)
        {
            // Self-moving object seen through glass (e.g. spinning ceiling fan) or moving mirrored lamp: follow
            // immediately so the departing blade/lamp does not trail behind glass.
            most = 1.0;
            steady = now;
        }
    }
    // Counted up to kSteadyFrames, the history is as long as it may get.
    float frames = state.frames + 1.0;
    frames = frames < kSteadyFrames ? min(frames, most) : most;
    steady = lerp(steady, now, 1.0 / frames);
    // Mark reactive texels (moving mirrored lamps, self-moving objects behind glass) with frames = 0 so the next
    // frame does not smear them.
    state.frames = reactive > 0.5 ? 0.0 : min(frames, kSteadyFrames - 1.0);
    Random random = Random(id.xy, frame.frameIndex, kRandomNetworkSteady);
    // Round to nearest f16 before storing to Rgba16Float so RTZ stores do not bias long steady histories down.
    float3 stored = select(steady > 0.0 && steady < 6e4, asfloat(asuint(steady) + 0x1000u), steady);
    gStorageTextures[gParams.steadyOut][id.xy] =
        all(isfinite(steady)) ? float4(stored, packSteady(state, random.next2())) : float4(0.0);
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
