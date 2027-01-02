// SPDX-License-Identifier: Apache-2.0
// Temporal anti-aliasing and upscaling, internal to native, of images without light or noise: the
// albedo that the network's light is multiplied by, and the solid view (docs/rendering.md §7.2). Per
// native pixel:
// Of an image that is native already (docs/rendering.md §7.8) it is temporal anti-aliasing alone.
//   1. Current sample: Gaussian reconstruction from the 3x3 jittered internal samples around the
//      pixel's position, sigma 0.4 native pixels (calibrated on gate T: a sigma fixed in internal
//      pixels blurs low scales and aliases at 1.0). It counts by how near the samples are: at a scale
//      of 0.375 one is in the pixel every seventh frame, and the others are those of its neighbours.
//   2. History: motion of the closest sample in the 3x3, glass included (sky pixels reproject their view
//      direction), then a 5-tap Catmull-Rom history fetch.
//   3. Rectification: YCoCg variance clip, gamma 1.0, 1.25 once the history exceeds 8 frames, within the
//      range of the samples. Only where the image has changed or something moves: samples farther apart than
//      the pixels do not show their detail, and the clip took it out of the history.
//   4. Blend: alpha = max(weight / sum of the weights, 0.8 * reactive).
// All of it works on historyFromTint() of the image. The history holds that and the sum of the weights, negative where
// something moved; a pixel whose history falls off-screen restarts.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";
import "common/history.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<TaauParams> gParams;

static const float kSigma = 0.4; // Native pixels.
static const float kWideSigma = 0.5; // Internal pixels.
static const float kWideShare = 0.02;
static const float kAtRest = 2.0;
static const int2 kCross[5] = {int2(0, 0), int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1)};

float3 toYCoCg(float3 c)
{
    return float3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * c.r - 0.5 * c.b, -0.25 * c.r + 0.5 * c.g - 0.25 * c.b);
}

float3 fromYCoCg(float3 c)
{
    float t = c.x - c.z;
    return float3(t + c.y, c.x + c.z, t - c.y);
}

// Clips `history` toward the box centre along the line to it (Karis 2014), in YCoCg.
float3 clipToBox(float3 history, float3 centre, float3 extent)
{
    float3 offset = history - centre;
    float3 units = abs(offset / max(extent, float3(1e-6)));
    float largest = max(units.x, max(units.y, units.z));
    return largest > 1.0 ? centre + offset / largest : history;
}

// Whether the surface at the pixel centre `raster`, of depth `depth`, moves itself, rather than the camera alone.
bool movesItself(FrameConstants* frame, float2 raster, float depth, float2 motion)
{
    if (orthographic(frame)) // The network's depth is not that of the view.
    {
        return true;
    }
    float2 ndc = raster / float2(frame.extent) * 2.0 - 1.0;
    float4 clip = mul(frame.prevViewProjection, mul(frame.inverseViewProjection, float4(ndc, depth, 1.0)));
    float2 still = (clip.xy / clip.w * 0.5 + 0.5) * float2(frame.extent) - (raster + frame.jitter);
    return clip.w <= 0.0 || any(abs(still - motion) > 0.1);
}

// Whether the image has changed since the history, 0 to 1, from the samples of this frame and the history at the same
// places. Detail finer than the samples makes them differ, but not all to the same side.
float changed(FrameConstants* frame, float2 offsets[5], float3 samples[5], float2 previous)
{
    float2 nativeSize = float2(frame.nativeExtent);
    float3 sum = float3(0.0);
    float squares = 0.0;
    float level = 0.0;
    for (int i = 0; i < 5; ++i)
    {
        float3 before = historyTap(gParams.historyIn, frame.clampSampler, (previous + offsets[i]) / nativeSize);
        float3 apart = samples[i] - before;
        sum += apart;
        squares += dot(apart, apart);
        level += dot(samples[i] + before, samples[i] + before);
    }
    float common = dot(sum, sum) / 5.0;
    float2 threshold = any(frame.jitter != 0.0) ? float2(0.0009, 0.01) : float2(1e-5, 4e-4);
    return smoothstep(0.5, 0.85, common / max(squares, 1e-12)) *
           smoothstep(threshold.x, threshold.y, common / max(level * 0.25, 1e-6));
}

[shader("compute")]
[numthreads(8, 8, 1)]
void taauMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.nativeExtent))
    {
        return;
    }
    float2 internalSize = float2(frame.extent);
    float2 nativeSize = float2(frame.nativeExtent);
    // The output pixel's centre in internal pixels; internal sample p sits at p + 0.5 + jitter.
    float2 q = (float2(id.xy) + 0.5) * internalSize / nativeSize;
    int2 nearest = int2(floor(q - frame.jitter));
    float sigma = kSigma * internalSize.x / nativeSize.x; // Internal pixels.

    float3 sum = float3(0.0);
    float weights = 0.0;
    float3 m1 = float3(0.0);
    float3 m2 = float3(0.0);
    float3 lowest = float3(1e30);
    float3 highest = float3(-1e30);
    float closest = 0.0;
    int2 closestPixel = int2(-1);
    bool toon = false; // Its light is in the image, and has no noise.
    // Weights of the columns and rows, whose products are the Gaussian's.
    int2 last = int2(frame.extent) - 1;
    float3x2 offsets;
    for (int i = 0; i < 3; ++i)
    {
        offsets[i] = float2(clamp(nearest + i - 1, int2(0), last)) + 0.5 + frame.jitter - q;
    }
    float3x2 w = exp(-offsets * offsets / (2.0 * sigma * sigma));
    float3x2 wide = exp(-offsets * offsets / (2.0 * kWideSigma * kWideSigma));
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 p = clamp(nearest + int2(dx, dy), int2(0), last);
            float4 tint = gStorageTextures[gParams.radiance][p];
            float3 c = historyFromTint(tint.rgb);
            // Where no sample is near, those around it smoothly, until one is.
            float weight = w[dx + 1].x * w[dy + 1].y + kWideShare * wide[dx + 1].x * wide[dy + 1].y;
            if (gParams.output == kNoSignal) // NetworkGuidesParams::tint.
            {
                weight *= abs(tint.a);
                toon = toon || tint.a < 0.0;
            }
            sum += c * weight;
            weights += weight;
            float3 y = toYCoCg(c);
            m1 += y;
            m2 += y * y;
            lowest = min(lowest, y);
            highest = max(highest, y);
            float depth = gSampledTextures[gParams.depth].Load(int3(p, 0)).r;
            if (depth > closest)
            {
                closest = depth;
                closestPixel = p;
            }
        }
    }
    float3 current = sum / weights;
    float usual = min(2.0 * 3.14159265 * sigma * sigma, 1.0); // Sum of the weights, on average.

    float2 motion;
    bool moving = false;
    if (closestPixel.x >= 0)
    {
        motion = gStorageTextures[gParams.motion][closestPixel].xy;
        moving = movesItself(frame, float2(closestPixel) + 0.5, closest, motion);
    }
    else
    {
        // Sky: reproject the view direction (a point at infinity).
        float4 clip = previousSkyClip(frame, q - frame.jitter);
        motion = clip.w > 0.0 ? (clip.xy / clip.w * 0.5 + 0.5) * internalSize - q : float2(-1e6);
    }
    float2 previous = (q + motion) / internalSize * nativeSize;

    float historyLength = 0.0;
    bool moved = false;
    float3 history = float3(0.0);
    if (gParams.historyValid != 0 && all(previous >= 0.0) && all(previous < nativeSize))
    {
        float length = gSampledTextures[gParams.historyIn].Load(int3(int2(previous), 0)).a;
        historyLength = abs(length);
        if (gParams.distance != kNoSignal && closestPixel.x >= 0 &&
            uncovered(gParams.distance, gParams.distanceBefore, clamp(nearest, int2(0), last), int2(previous),
                      int2(frame.nativeExtent), gStorageTextures[gParams.motion][clamp(nearest, int2(0), last)].xyz))
        {
            historyLength = 0.0;
        }
        moved = length < 0.0;
        history = catmullRom(gParams.historyIn, frame.clampSampler, previous, nativeSize);
        // Beside a hard edge the filter overshoots, which would stay as a dark line around a lamp.
        float3 least = float3(1e30);
        float3 most = float3(-1e30);
        for (int i = 0; i < 4; ++i)
        {
            int2 p = clamp(int2(floor(previous - 0.5)) + int2(i & 1, i >> 1), int2(0), int2(frame.nativeExtent) - 1);
            float3 near = gSampledTextures[gParams.historyIn].Load(int3(p, 0)).rgb;
            least = min(least, near);
            most = max(most, near);
        }
        history = clamp(history, least, most);
    }
    if (historyLength > 0.0)
    {
        float2 places[5];
        float3 samples[5];
        for (int i = 0; i < 5; ++i)
        {
            int2 p = clamp(nearest + kCross[i], int2(0), last);
            places[i] = (float2(p) + 0.5 + frame.jitter - q) * nativeSize / internalSize;
            samples[i] = historyFromTint(gStorageTextures[gParams.radiance][p].rgb);
        }
        float3 mean = m1 / 9.0;
        float3 deviation = sqrt(max(m2 / 9.0 - mean * mean, float3(0.0)));
        float gamma = historyLength > 8.0 * usual ? 1.25 : 1.0;
        // Within the samples' range too: beside a hard edge the box reaches past both of its sides, and
        // kept the overshoot of the Catmull-Rom history as a line of dark dots.
        float3 low = max(mean - gamma * deviation, lowest);
        float3 high = min(mean + gamma * deviation, highest);
        float3 clipped = fromYCoCg(clipToBox(toYCoCg(history), 0.5 * (low + high), 0.5 * (high - low)));
        float change = changed(frame, places, samples, previous);
        history = lerp(history, clipped, moving || moved ? 1.0 : change);
        // What has moved away left its own image in most of the history.
        historyLength = moved && !moving ? min(historyLength, usual) : historyLength;
        if (toon)
        {
            historyLength = lerp(historyLength, min(historyLength, 4.0 * usual), change);
        }
    }
    // At rest no fetch blurs the history, and a longer one steadies thin bright lines, the rims of glasses above all.
    bool rests = dot(motion, motion) < 1e-4;
    historyLength = min(historyLength + weights, gParams.maxHistory * usual * (rests && !toon ? kAtRest : 1.0));
    int2 sample = clamp(nearest, int2(0), last);
    float reactive = gParams.reactive != kNoSignal ? gStorageTextures[gParams.reactive][sample].r
                                                   : gStorageTextures[gParams.motion][sample].w;
    float alpha = max(weights / historyLength, 0.8 * reactive);
    float3 result = lerp(history, current, alpha);
    if (!all(isfinite(result)))
    {
        // It would stay in the history, and spread through its filter.
        result = float3(0.0);
        historyLength = 0.0;
    }
    historyLength = lerp(historyLength, min(historyLength, weights), reactive); // It holds that much less.
    // Round to nearest f16 before storing to Rgba16Float so round-toward-zero stores do not bias bright tints down.
    float3 stored = select(result > 0.0 && result < 6e4, asfloat(asuint(result) + 0x1000u), result);
    gStorageTextures[gParams.historyOut][id.xy] = float4(stored, moving ? -historyLength : historyLength);
    if (gParams.output != kNoSignal)
    {
        gStorageTextures[gParams.output][id.xy] = float4(tintFromHistory(result) / gParams.exposure, 1.0);
    }
}
