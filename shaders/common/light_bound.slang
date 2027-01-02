// SPDX-License-Identifier: Apache-2.0
// The most light that one indirect ray may bring (docs/rendering.md §5.2). What a few rays find beside a lamp lights
// the pixels around as sparks, yet is little of the light of a room; a room that one sunlit patch lights has all its
// light from a few rays. So no bound is right everywhere: gi_trace counts its rays by how many times the usual light of
// their place they bring, and cache_resolve takes the bound for the next frame where kMostLost of it all would be lost.
// What is lost in a region comes back there without its noise, as the usual light of each place.

import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/radiance_cache.slang";
import "common/random.slang";
import "common/sampling.slang";

static const float kMostLost = 0.5;
static const float kLeastBound = 4.0;      // Times the usual: where no ray brings more, nothing is lost.
static const float kUsualLightCells = 3.0; // Across the area around a place that tells its usual light.
static const float kUnseenLight = 0.05;    // Exposed.
static const float kUnknownLight = 0.5;    // Exposed: the usual light where the cache knows none yet.
// A dark thing in a cell of bright plaster would be taken for one that gets much light.
static const float kLeastCellTint = 0.3;

static const uint kBins = 64;
static const float kBinsPerStop = 2.0;
static const float kLeastLog = -10.0; // Of the lowest bin, log2.
static const uint kCounted = 64;      // What one ray adds, so that the decay has digits.
static const uint kBinDecay = 1;      // Two frames count, so that the bound follows a light that comes on.
static const uint kEnoughRays = 2048; // Fewer, in a tiny image, tell no bound.
static const uint kColdFrames = 8;    // Nor do the first frames of an empty cache.
static const uint kBoundSlot = kBins;      // The bound, as the bits of a float.
static const uint kFramesSlot = kBins + 1; // Frames since the cache was empty, up to kColdFrames.

// Then the regions, hashed cells of the face of a surface and steps of its light. Three sums for each: the usual light
// of its rays, the light that they lose, and all that they bring. And what cache_resolve finds from them, as the bits
// of a float: the share of the usual light to give back. gi_trace adds to the sums and reads only this.
static const uint kRegionWords = 4;
static const uint kRegionSlot = kBins + 2;
static const uint kRegions = (kRayLightWords - kRegionSlot) / kRegionWords;
static const uint kRegionLevels = 1;     // Above the coarsest cache cells: 0.4 m up to 4 m away.
static const float kRegionStops = 1.0;   // Of light.
static const uint kRegionDecay = 5;      // 32 frames count.
static const float kRegionScale = 4.0;   // Fixed point of the sums.
static const float kMostCounted = 256.0; // Of one ray: rarer light would make its region flicker.
static const float kRegionPrior = 8.0;   // Rays that lose nothing, for a region that few have met.
// The usual light is no less than this share of what the rays bring. It is when a light has just come on, and where a
// place is taken for one behind a wall.
static const float kLeastUsual = 0.5;

// What a ray brings a place, by the light that usually comes there: the cache knows it, and what is too dark to be seen
// counts as usual too.
struct RayLight
{
    float3 usual; // Radiance of the place.
    float times;
    uint region;
    // Exposed luminances, in units of the region's step of light: the usual one, 0 where the cache knows none, and that
    // which counts as one time.
    float usualSum;
    float once;
};

// The light of one of the coarsest cache cells, which have the most samples, within `cells` of them around a place.
float3 coarseLight(FrameConstants* frame, float3 position, float3 normal, float cells, inout Random random)
{
    uint level = cacheBaseLevel(frame, position) + kCacheLevels - 1;
    float2 apart = (random.next2() - 0.5) * (cells * kCacheCellSize * float(1u << level));
    float3 t;
    float3 b;
    basis(normal, t, b);
    float3 light;
    CacheKey cell = cacheKeyOnAxis(frame, position + t * apart.x + b * apart.y, normalAxis(normal), level);
    cacheLookupKey(frame, cell, light);
    return light;
}

// The light that the cache knows at a place. Its cell jumps when a rare ray brings it much light, so it counts as no
// brighter than the brighter one of two around it. Those alone would tell the light behind a wall.
float3 usualLight(FrameConstants* frame, float3 position, float3 normal, inout Random random)
{
    float3 here = coarseLight(frame, position, normal, 1.0, random);
    float around = max(luminance(coarseLight(frame, position, normal, kUsualLightCells, random)),
                       luminance(coarseLight(frame, position, normal, kUsualLightCells, random)));
    return around > 0.0 ? here * min(1.0, around / max(luminance(here), 1e-30)) : here;
}

// `specular`: how many times its diffuse light the place reflects besides.
RayLight rayLightAt(FrameConstants* frame, float3 position, float3 normal, float specular, float3 radiance,
                    inout Random random)
{
    RayLight r;
    r.usual = usualLight(frame, position, normal, random) * (1.0 + specular);
    float usual = luminance(r.usual) * frame.exposure;
    float once = usual > 0.0 ? usual + kUnseenLight : kUnknownLight;
    r.times = luminance(radiance) * frame.exposure / once;
    // Random points and steps of light hide the edges of the regions. The light tells the two sides of a wall apart
    // whose floor is one.
    uint level = cacheBaseLevel(frame, position) + kCacheLevels - 1 + kRegionLevels;
    float2 apart = (random.next2() - 0.5) * (kCacheCellSize * float(1u << level));
    float3 t;
    float3 b;
    basis(normal, t, b);
    uint place = cacheKeyOnAxis(frame, position + t * apart.x + b * apart.y, normalAxis(normal), level).slot;
    int step = int(floor(log2(max(usual, 1e-6)) / kRegionStops + random.next()));
    r.region = pcgHash(place ^ uint(step)) % kRegions;
    float unit = exp2(float(step) * kRegionStops);
    r.usualSum = usual / unit;
    r.once = once / unit;
    return r;
}

// `light` of `r` within the bound, as on a white surface like the result, and what the rays of its region lose to it on
// average. `tint`: what the place reflects.
float3 boundedRayLight(FrameConstants* frame, RayLight r, float3 light, float3 tint)
{
    uint bound = frame.rayLightBins[kBoundSlot];
    if (bound == 0) // Too little has been counted.
    {
        return light;
    }
    float lost = asfloat(frame.rayLightBins[kRegionSlot + kRegionWords * r.region + 3]);
    return light * min(1.0, asfloat(bound) / max(r.times, 1e-30)) + r.usual * lost / max(tint, float3(kLeastCellTint));
}

void countRayLight(FrameConstants* frame, RayLight r, inout Random random)
{
    uint bin = uint(clamp((log2(max(r.times, 1e-6)) - kLeastLog) * kBinsPerStop, 0.0, float(kBins - 1)));
    InterlockedAdd(frame.rayLightBins[bin], kCounted);
    uint bound = frame.rayLightBins[kBoundSlot];
    if (r.usualSum > 0.0 && bound != 0)
    {
        uint sums = kRegionSlot + kRegionWords * r.region;
        float3 light = float3(r.usualSum, max(r.times - asfloat(bound), 0.0) * r.once, r.times * r.once);
        light = min(light, kMostCounted) * kRegionScale + random.next();
        InterlockedAdd(frame.rayLightBins[sums], uint(light.x));
        InterlockedAdd(frame.rayLightBins[sums + 1], uint(light.y));
        InterlockedAdd(frame.rayLightBins[sums + 2], uint(light.z));
    }
}

uint decayed(uint n, uint shift)
{
    return n - ((n + (1u << shift) - 1) >> shift);
}

void resolveRayLightRegion(FrameConstants* frame, uint region)
{
    // No pointer to them: storing through one crashes Intel's compiler (#231).
    uint sums = kRegionSlot + kRegionWords * region;
    // Always rounding the loss up erases a lone count in one frame. Share the rounding
    // threshold across sums so the lost part can never overtake the total.
    const uint mask = (1u << kRegionDecay) - 1u;
    uint threshold = pcgHash(region ^ pcgHash(frame.frameIndex)) & mask;
    uint n[3];
    [unroll]
    for (uint i = 0; i < 3; ++i)
    {
        uint count = frame.rayLightBins[sums + i];
        n[i] = count - (count >> kRegionDecay) - uint((count & mask) > threshold);
        frame.rayLightBins[sums + i] = n[i];
    }
    float usual = max(float(n[0]), float(n[2]) * kLeastUsual);
    frame.rayLightBins[sums + 3] = asuint(float(n[1]) / (usual + kRegionPrior * kRegionScale));
}

// Once per frame, while nothing counts.
void resolveRayLightBound(FrameConstants* frame)
{
    float all = 0.0;   // Rays,
    float total = 0.0; // and their light.
    [loop]
    for (uint i = 0; i < kBins; ++i)
    {
        all += float(frame.rayLightBins[i]);
        total += float(frame.rayLightBins[i]) * exp2((float(i) + 0.5) / kBinsPerStop + kLeastLog);
    }
    float rays = 0.0;  // Above the bound,
    float light = 0.0; // and their light.
    float bound = 0.0;
    [loop]
    for (uint j = kBins; j > 0; --j)
    {
        uint n = frame.rayLightBins[j - 1];
        rays += float(n);
        light += float(n) * exp2((float(j) - 0.5) / kBinsPerStop + kLeastLog);
        float edge = exp2(float(j - 1) / kBinsPerStop + kLeastLog);
        if (edge >= kLeastBound && light - rays * edge <= kMostLost * total)
        {
            bound = edge;
        }
        frame.rayLightBins[j - 1] = decayed(n, kBinDecay);
    }
    uint frames = frame.rayLightBins[kFramesSlot];
    frame.rayLightBins[kBoundSlot] = frames == kColdFrames && all > float(kEnoughRays * kCounted) ? asuint(bound) : 0;
    frame.rayLightBins[kFramesSlot] = min(frames + 1, kColdFrames);
}
