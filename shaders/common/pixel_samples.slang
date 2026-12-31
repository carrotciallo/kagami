// SPDX-License-Identifier: Apache-2.0
// The samples that a lighting grid took at one pixel of the frame (docs/rendering.md §6.4): their mean, their number
// and the instance. A frame lights one pixel of a block, so that a still pixel gets a sample of its own every k * k
// frames, and its own detail from them, which the histories of the grid cannot hold: to them the block is one pixel.
// For what changes from pixel to pixel: glass, and the reflections of smooth surfaces.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/random.slang";
import "common/sampling.slang";

struct PixelSamples
{
    float3 mean;
    float count;
    float gain; // From the luminance of `mean`, which leaves outliers out, to that of all samples.
    uint instance;
};

static const float kMaxSamples = 24.0;
static const float kMaxMovedSamples = 6.0; // Where the surface moves: a mean that is resampled every frame blurs.
// Of the count, halvings per pixel that what the surface shows may have moved on it.
static const float kSlipLoss = 0.01;
static const float kCountSteps = 8.0; // Per sample, as stored.
static const float kSwitchedSamples = 1.0; // Where lamps have switched or something moved in what the pixel shows.
static const float kSampledStill = 0.1; // Pixels that a surface may move by.
static const float kSampleOutlier = 0.25; // One over the exposed luminance that halves a sample's weight.
static const float kFewSamples = 8.0; // Up to which the mean of a pixel may itself be an outlier among its neighbours'.
static const uint kInstanceMask = 0xfff;
static const float kGainSteps = 256.0;   // Per doubling, 12 bits.
static const float kMaxGlint = 1024.0;   // Exposed luminance that a sample adds to the gain at most.
static const float kMaxGain = 16.0;
static const uint kGainTaps = 32;
static const float kGainReach = 12.0; // Pixels.
static const float kPaneGainReach = 1.5; // On a flat pane.
static const float kSampledRoughness = 0.4; // Of opaque surfaces, up to which their reflections have samples.
static const float kMetalShare = 0.1; // Of the specular albedo: the most that a metal's diffuse albedo may be.

// Whether a surface's samples hold its direct light too, as a metal's do, which reflects all light by the same lobe.
bool samplesDirect(float3 diffuseAlbedo, float3 specularAlbedo)
{
    return luminance(diffuseAlbedo) < kMetalShare * luminance(specularAlbedo);
}

// What the samples of a pixel hold: of smooth surfaces the reflection, of rough ones where the surface turns or ends
// within a block, all light over the sum of both albedos, for the pixels between lit ones of other surfaces.
static const uint kSampledNothing = 0;
static const uint kSampledReflection = 1;
static const uint kSampledLight = 2;
static const int kEdgeReach = 2;           // Pixels.
static const float kEdgeCosine = 0.95;

uint sampledKind(uint2 extent, uint normals, uint visibility, uint2 pixel, float4 normal)
{
    if (normal.w < kSampledRoughness)
    {
        return kSampledReflection;
    }
    uint instance = gStorageTexturesUint[visibility][pixel].x;
    for (uint i = 0; i < 4; ++i)
    {
        int2 q = int2(pixel) + (i < 2 ? int2(kEdgeReach, 0) : int2(0, kEdgeReach)) * ((i & 1) != 0 ? 1 : -1);
        q = clamp(q, int2(0), int2(extent) - 1);
        if (dot(gStorageTextures[normals][q].xyz, normal.xyz) < kEdgeCosine ||
            gStorageTexturesUint[visibility][q].x != instance)
        {
            return kSampledLight;
        }
    }
    return kSampledNothing;
}

// A shared exponent of 5 bits, 9 bits a channel.
PixelSamples loadSamples(uint texture, uint2 pixel)
{
    uint2 v = gStorageTexturesUint[texture][pixel].xy;
    float scale = exp2(float(v.x >> 27) - 24.0);
    PixelSamples s;
    s.mean = float3(float(v.x & 511u), float((v.x >> 9) & 511u), float((v.x >> 18) & 511u)) * scale;
    s.count = float(v.y >> 24) / kCountSteps;
    s.gain = exp2(float((v.y >> 12) & 0xfff) / kGainSteps);
    s.instance = v.y & kInstanceMask;
    return s;
}

void storeSamples(uint texture, uint2 pixel, PixelSamples s)
{
    float3 c = clamp(s.mean, float3(0.0), float3(6e4));
    float e = clamp(floor(log2(max(max(c.x, c.y), max(c.z, 1e-6)))) + 1.0, -15.0, 16.0);
    uint3 m = min(uint3(c * exp2(9.0 - e) + 0.5), uint3(511));
    uint packed = m.x | (m.y << 9) | (m.z << 18) | (uint(e + 15.0) << 27);
    uint gain = min(uint(log2(max(s.gain, 1.0)) * kGainSteps + 0.5), 0xfff);
    uint count = uint(s.count * kCountSteps + 0.5);
    gStorageTexturesUint[texture][pixel] = uint4(packed, (count << 24) | (gain << 12) | s.instance, 0, 0);
}

// A lamp in a curved surface is a dot far smaller than a pixel, which one sample in many hits: it counts for less than
// the others, and a lamp that most of them see keeps its light.
float sampleWeight(float3 light)
{
    return 1.0 / (1.0 + luminance(light) * kSampleOutlier);
}

// The same for the mean, of luminance `y`, of `count` samples, among those of the pixels around.
float outlierWeight(float y, float count)
{
    return 1.0 / (1.0 + y * kSampleOutlier * (1.0 + kFewSamples / max(count, 0.125)));
}

// Where the previous frame showed the sky that `pixel` does, in its pixels without the jitter.
float2 skyBefore(FrameConstants* frame, uint2 pixel)
{
    float4 clip = mul(frame.prevViewProjection, float4(cameraRay(frame, float2(pixel) + 0.5), 0.0));
    return (clip.xy / clip.w * 0.5 + 0.5) * float2(frame.prevInternalExtent) - frame.jitter - 0.5;
}

// The jitter shows and hides the edges of a surface: its samples wait while the camera rests.
void holdSamples(FrameConstants* frame, uint from, uint to, uint2 pixel, bool valid)
{
    bool still = valid && !orthographic(frame) && length(skyBefore(frame, pixel) - float2(pixel)) < kSampledStill;
    gStorageTexturesUint[to][pixel] = still ? gStorageTexturesUint[from][pixel] : uint4(0);
}

// The weights of the four taps about `f`, from the second one on.
float4 catmullRom(float f)
{
    float f2 = f * f;
    float f3 = f2 * f;
    return float4(-0.5 * f3 + f2 - 0.5 * f, 1.5 * f3 - 2.5 * f2 + 1.0, -1.5 * f3 + 2.0 * f2 + 0.5 * f, 0.5 * f3 - 0.5 * f2);
}

// What `pixel` holds from the frames before: nothing if `instance` was not there. A camera that turns takes all that a
// pixel shows along; one that moves shifts what lies behind or in the surface against it, and the samples lose their
// weight as that adds up.
PixelSamples keptSamples(FrameConstants* frame, uint texture, uint2 pixel, uint instance, float2 motion, bool valid)
{
    PixelSamples s;
    s.mean = float3(0.0);
    s.count = 0.0;
    s.gain = 1.0;
    s.instance = frame.instances[instance].historyId & kInstanceMask;
    if (!valid)
    {
        return s;
    }
    float2 at = previousPixel(frame, pixel, motion) - (frame.jitter - frame.prevJitter) - 0.5;
    if (length(at - float2(pixel)) < kSampledStill)
    {
        PixelSamples own = loadSamples(texture, pixel);
        if (own.instance != s.instance)
        {
            return s;
        }
        s = own;
    }
    else
    {
        int2 base = int2(floor(at));
        float4 wx = catmullRom(at.x - float(base.x));
        float4 wy = catmullRom(at.y - float(base.y));
        float weights = 0.0;
        float count = 0.0;
        // Bilinear: beside an outlier the negative weights would be cut off, and light would come from nothing.
        float total = 0.0;
        float counts = 0.0;
        float3 low = float3(1e9);
        float3 high = float3(0.0);
        for (uint i = 0; i < 16; ++i)
        {
            uint2 k = uint2(i & 3, i >> 2);
            int2 q = base + int2(k) - 1;
            if (any(q < 0) || any(q >= int2(frame.extent)))
            {
                continue;
            }
            PixelSamples tap = loadSamples(texture, uint2(q));
            if (tap.instance != s.instance || tap.count <= 0.0)
            {
                continue;
            }
            float held = wx[k.x] * wy[k.y] * tap.count;
            float w = held * sampleWeight(tap.mean);
            s.mean += tap.mean * w;
            count += held;
            weights += w;
            if (all(k == 1 || k == 2))
            {
                float2 part = lerp(1.0 - frac(at), frac(at), float2(k - 1));
                total += luminance(tap.mean) * tap.gain * part.x * part.y * tap.count;
                counts += part.x * part.y * tap.count;
                low = min(low, tap.mean);
                high = max(high, tap.mean);
            }
        }
        if (weights <= 1e-3 || any(high < low))
        {
            s.mean = float3(0.0);
            return s;
        }
        s.mean = clamp(s.mean / weights, low, high);
        s.gain = max(total / max(counts * luminance(s.mean), 1e-6), 1.0);
        float slip = orthographic(frame) ? 0.0 : length(skyBefore(frame, pixel) - at);
        s.count = clamp(count, 0.0, kMaxMovedSamples) * exp2(-slip * kSlipLoss);
    }
    s.mean = min(s.mean * frame.exposureRatio, float3(6e4));
    s.count = (frame.flags & kFrameLampsSwitched) != 0 ? min(s.count, kSwitchedSamples) : s.count;
    return s;
}

void addSample(inout PixelSamples s, float3 light)
{
    s.count = min(s.count + 1.0, kMaxSamples);
    float before = (s.count - 1.0) * sampleWeight(s.mean);
    float now = sampleWeight(light);
    float all = lerp(luminance(s.mean) * s.gain, min(luminance(light), kMaxGlint), 1.0 / s.count);
    s.mean = lerp(s.mean, light, now / (before + now));
    s.gain = max(all / max(luminance(s.mean), 1e-6), 1.0);
}

// `filtered`, which counts for `prior` samples, with those of the pixels around `pixel` on the same instance, which
// count `spread` per axis. w: how many samples of `pixel` itself there are.
float4 withSamples(FrameConstants* frame, uint texture, uint2 pixel, uint instance, float3 filtered, float prior,
                   float spread = 0.5)
{
    uint identity = frame.instances[instance].historyId & kInstanceMask;
    float weights = prior * sampleWeight(filtered);
    float3 sum = filtered * weights;
    float own = 0.0;
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            int2 q = int2(pixel) + int2(x, y);
            if (any(q < 0) || any(q >= int2(frame.extent)))
            {
                continue;
            }
            PixelSamples s = loadSamples(texture, uint2(q));
            float w = (x == 0 ? 1.0 : spread) * (y == 0 ? 1.0 : spread) * s.count *
                      outlierWeight(luminance(s.mean), s.count);
            w = s.instance == identity ? w : 0.0;
            own = x == 0 && y == 0 && w > 0.0 ? s.count : own;
            sum += s.mean * w;
            weights += w;
        }
    }
    return float4(sum / weights, own);
}

static const int kSmoothReach = 2;            // Pixels.
static const float kSampleVariance = 3.0;    // Of one sample, relative to the square of the mean.

// `light`, which withSamples() found for `pixel`, with the samples of a wider area that differ from it by no more than
// so few of them are off: noise goes, edges stay, and with every further sample the area shrinks.
float3 smoothSamples(FrameConstants* frame, uint texture, uint2 pixel, uint instance, float3 light)
{
    uint identity = frame.instances[instance].historyId & kInstanceMask;
    float middle = luminance(light);
    float weights = sampleWeight(light);
    float3 sum = light * weights;
    for (int y = -kSmoothReach; y <= kSmoothReach; ++y)
    {
        for (int x = -kSmoothReach; x <= kSmoothReach; ++x)
        {
            int2 q = int2(pixel) + int2(x, y);
            if (any(q < 0) || any(q >= int2(frame.extent)))
            {
                continue;
            }
            PixelSamples s = loadSamples(texture, uint2(q));
            if (s.instance != identity || s.count <= 0.0)
            {
                continue;
            }
            float tap = luminance(s.mean);
            float apart = (tap - middle) / max(tap + middle, 1e-5);
            float w = min(s.count, 4.0) * 0.25 * exp(-apart * apart * s.count / kSampleVariance) * sampleWeight(s.mean);
            sum += s.mean * w;
            weights += w;
        }
    }
    return sum / weights;
}

// `light` of `pixel` with what addSample(), withSamples() and smoothSamples() left out as outliers: the surface about
// it gets that much brighter, as each outlier alone is a dot. What is brighter than its surroundings gains no more
// than they do.
float3 withOutliers(FrameConstants* frame, uint texture, uint2 pixel, uint instance, float3 light, float reach)
{
    uint identity = frame.instances[instance].historyId & kInstanceMask;
    float turn = float(pcgHash(pixel.x ^ pcgHash(pixel.y ^ pcgHash(frame.frameIndex))) & 0xffff) * (2.0 * kPi / 65536.0);
    float all = 0.0;
    float kept = 0.0;
    float counts = 0.0;
    float weights = 0.0;
    for (uint i = 0; i < kGainTaps; ++i)
    {
        float angle = turn + 2.4 * float(i);
        float away = reach * sqrt((float(i) + 0.5) / float(kGainTaps));
        int2 q = int2(pixel) + int2(round(float2(cos(angle), sin(angle)) * away));
        if (any(q < 0) || any(q >= int2(frame.extent)))
        {
            continue;
        }
        PixelSamples s = loadSamples(texture, uint2(q));
        float count = s.instance == identity ? s.count : 0.0;
        float y = luminance(s.mean);
        float w = count * outlierWeight(y, s.count) * sampleWeight(s.mean);
        all += y * s.gain * count;
        counts += count;
        kept += y * w;
        weights += w;
    }
    if (kept <= 0.0)
    {
        return light;
    }
    kept /= weights;
    float gain = clamp(all / (counts * kept), 1.0, kMaxGain);
    return light * (1.0 + (gain - 1.0) * min(1.0, kept / max(luminance(light), 1e-6)));
}
