// SPDX-License-Identifier: Apache-2.0
// Temporal anti-aliasing and upscaling, internal to native (docs/rendering.md §7.2). Per native
// pixel:
//   1. Current sample: Gaussian reconstruction from the 3x3 jittered internal samples around the
//      pixel's position, sigma 0.4 native pixels (calibrated on gate T: a sigma fixed in internal
//      pixels blurs low scales and aliases at 1.0).
//   2. History: motion of the closest sample in the 3x3, glass included (sky pixels reproject their view
//      direction), then a 5-tap Catmull-Rom history fetch.
//   3. Rectification: YCoCg variance clip, gamma 1.0, 1.25 once the history exceeds 8 frames, within the
//      range of the samples.
//   4. Lighting that moved: where the mean of the history differs from that of the 3x3 samples, in units
//      of their deviation, the history is dropped, and a wider Gaussian makes up for it (movedLighting).
//      Only where the denoiser found direct light that moves (dn_dynamic).
//   5. Blend: alpha = max(1 / historyLength, max(0.8 * reactive, moved)) with the anti-flicker weight
//      1 / (1 + Y) on each side, Y the pre-exposed luminance (faded out with `moved` so dark shadow
//      history does not cling to newly lit pixels).
// The history holds pre-exposed rgb and the history length; a pixel whose history falls off-screen
// restarts.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<TaauParams> gParams;

static const float kSigma = 0.4; // Native pixels.
// One frame alone needs a wider reconstruction, or the pixels follow the nearest internal sample.
static const float kSingleSigma = 0.42; // Internal pixels.
// What a sample counts that beside a lighting grid took the light of another surface, as none of its own was lit.
static const float kUnlitWeight = 0.02;
static const float kPlaneBend = 0.25; // In pixels, how far three samples in a row may be off a line (onePlane).
static const uint kUncoveredSamples = 7; // Of the 3x3 (uncovered).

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

float3 historyTap(float2 uv)
{
    return gSampledTextures[gParams.historyIn].SampleLevel(gSamplers[gParams.frame.linearSampler], uv, 0.0).rgb;
}

// 5-tap Catmull-Rom through bilinear taps (Jimenez 2016); `p` in native pixels.
float3 catmullRom(float2 p, float2 size)
{
    float2 centre = floor(p - 0.5) + 0.5;
    float2 f = p - centre;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 p0 = (centre - 1.0) / size;
    float2 p12 = (centre + w2 / w12) / size;
    float2 p3 = (centre + 2.0) / size;
    float3 sum = historyTap(float2(p12.x, p0.y)) * (w12.x * w0.y) + historyTap(float2(p0.x, p12.y)) * (w0.x * w12.y) +
                 historyTap(p12) * (w12.x * w12.y) + historyTap(float2(p3.x, p12.y)) * (w3.x * w12.y) +
                 historyTap(float2(p12.x, p3.y)) * (w12.x * w3.y);
    float weight = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return max(sum / weight, float3(0.0));
}

// How far, in [0, 1], the lighting has moved over a surface since the history was made: a shadow edge,
// which motion vectors know nothing of. The variance clip does not notice, as both sides of the edge
// are within its box: it kept the old edge until the box had left it, and the edge followed blocks of
// 3x3 internal pixels. `mean` and `deviation` are those of Y over the 3x3 samples, and `centre` is
// where the middle one was in the previous image. Only runs where dn_dynamic found moving direct light.
float movedLighting(float2 centre, float2 internalSize, float exposureRatio, float mean, float deviation)
{
    float contrast = saturate(deviation / (0.05 * mean + 1e-6) - 1.0);
    if (contrast == 0.0)
    {
        return 0.0;
    }
    // Four bilinear taps for the mean of three internal pixels squared.
    float2 o = 0.75 / internalSize;
    float3 sum = historyTap(centre + o) + historyTap(centre - o) + historyTap(centre + float2(o.x, -o.y)) +
                 historyTap(centre + float2(-o.x, o.y));
    float before = 0.25 * exposureRatio * toYCoCg(sum).x;
    return contrast * smoothstep(0.3, 0.7, abs(mean - before) / deviation);
}

// Whether the 3x3 samples lie on one plane, from their depths, which are linear in the image over a plane. The
// contrast across an edge of the geometry is no moving shadow: taking it for one showed a face thinner than an
// internal pixel, beside a glowing frame, at full strength in each frame whose jitter hit it.
bool onePlane(FrameConstants* frame, float depths[9], int2 pixel)
{
    float bend = max(max(abs(depths[0] + depths[8] - 2.0 * depths[4]), abs(depths[2] + depths[6] - 2.0 * depths[4])),
                     max(abs(depths[1] + depths[7] - 2.0 * depths[4]), abs(depths[3] + depths[5] - 2.0 * depths[4])));
    // The size of a pixel in depth. A perspective depth is near / z: over z it changes by itself times the change
    // of z over z.
    float size = pixelSizeAt(frame, float2(pixel), float3(0.0, 0.0, -1.0)) *
                 (orthographic(frame) ? length(frame.viewProjection[2].xyz) : depths[4]);
    return depths[4] > 0.0 && bend < kPlaneBend * size;
}

bool isNew(int2 pixel)
{
    float length = gStorageTextures[gParams.surfaceHistory][pixel].a;
    return length > 0.0 && length <= 1.0;
}

// Whether the previous frame hid what lies around `pixel`: dn_temporal found the surface of most of the 3x3
// samples nowhere in it. Not that of the middle one alone: at the outline of a still object the jitter shows
// two surfaces in turn, and a bar two samples wide finds itself in the previous frame only at times.
bool uncovered(int2 pixel, int2 last)
{
    if (!isNew(pixel))
    {
        return false; // Nearly everywhere.
    }
    uint count = 0;
    for (int i = 0; i < 9; ++i)
    {
        count += isNew(clamp(pixel + int2(i % 3, i / 3) - 1, int2(0), last)) ? 1 : 0;
    }
    return count >= kUncoveredSamples;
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
    float exposure = gParams.solid != 0 ? 1.0 : frame.exposure;
    float exposureRatio = gParams.solid != 0 ? 1.0 : frame.exposureRatio;
    // The output pixel's centre in internal pixels; internal sample p sits at p + 0.5 + jitter.
    float2 q = (float2(id.xy) + 0.5) * internalSize / nativeSize;
    int2 nearest = int2(floor(q - frame.jitter));
    float sigma = kSigma * internalSize.x / nativeSize.x; // Internal pixels.

    float3 sum = float3(0.0);
    float weights = 0.0;
    float3 singleSum = float3(0.0);
    float singleWeights = 0.0;
    float3 m1 = float3(0.0);
    float3 m2 = float3(0.0);
    float3 lowest = float3(1e30);
    float3 highest = float3(-1e30);
    bool unlitMiddle = false;
    float closest = 0.0;
    int2 closestPixel = int2(-1);
    float depths[9];
    // Weights of the columns and rows, whose products are the Gaussians'.
    int2 last = int2(frame.extent) - 1;
    float3x2 offsets;
    for (int i = 0; i < 3; ++i)
    {
        offsets[i] = float2(clamp(nearest + i - 1, int2(0), last)) + 0.5 + frame.jitter - q;
    }
    float3x2 w = exp(-offsets * offsets / (2.0 * sigma * sigma));
    float3x2 single = exp(-offsets * offsets / (2.0 * kSingleSigma * kSingleSigma));
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 p = clamp(nearest + int2(dx, dy), int2(0), last);
            float4 radiance = gStorageTextures[gParams.radiance][p];
            float3 c = radiance.rgb * exposure;
            float weight = w[dx + 1].x * w[dy + 1].y;
            bool unlit = radiance.a == kUnlitSample;
            weight *= unlit ? kUnlitWeight : 1.0;
            unlitMiddle = unlitMiddle || (unlit && dx == 0 && dy == 0);
            sum += c * weight;
            weights += weight;
            float singleWeight = single[dx + 1].x * single[dy + 1].y;
            singleSum += c * singleWeight;
            singleWeights += singleWeight;
            float3 y = toYCoCg(c);
            m1 += y;
            m2 += y * y;
            lowest = min(lowest, y);
            highest = max(highest, y);
            float depth = gSampledTextures[gParams.depth].Load(int3(p, 0)).r;
            depths[(dy + 1) * 3 + dx + 1] = depth;
            // What a mirror shows moves its own way: its frame, farther away at one side, would take that motion.
            float order = radiance.a > 0.0 ? depth + 1.0 : depth;
            if (depth > 0.0 && order > closest)
            {
                closest = order;
                closestPixel = p;
            }
        }
    }
    float3 current = sum / weights;

    float2 motion;
    if (closestPixel.x >= 0)
    {
        motion = gStorageTextures[gParams.motion][closestPixel].xy;
    }
    else
    {
        // Sky: reproject the view direction (a point at infinity).
        float4 clip = previousSkyClip(frame, q - frame.jitter);
        motion = clip.w > 0.0 ? (clip.xy / clip.w * 0.5 + 0.5) * internalSize - q : float2(-1e6);
    }
    float2 previous = (q + motion) / internalSize * nativeSize;

    int2 middle = clamp(nearest, int2(0), last);
    float historyLength = 0.0;
    float3 history = float3(0.0);
    if (gParams.historyValid != 0 && all(previous >= 0.0) && all(previous < nativeSize) &&
        (gParams.solid != 0 || !uncovered(middle, last)))
    {
        historyLength = gSampledTextures[gParams.historyIn].Load(int3(int2(previous), 0)).a;
        history = catmullRom(previous, nativeSize) * exposureRatio;
    }
    float moved = 0.0;
    if (historyLength > 0.0)
    {
        float3 mean = m1 / 9.0;
        float3 deviation = sqrt(max(m2 / 9.0 - mean * mean, float3(0.0)));
        float gamma = historyLength > 8.0 ? 1.25 : 1.0;
        // Within the samples' range too: beside a hard edge the box reaches past both of its sides, and
        // kept the overshoot of the Catmull-Rom history as a line of dark dots.
        float3 low = max(mean - gamma * deviation, lowest);
        float3 high = min(mean + gamma * deviation, highest);
        float3 clipped = fromYCoCg(clipToBox(toYCoCg(history), 0.5 * (low + high), 0.5 * (high - low)));
        // The box of an unlit sample is that of other surfaces.
        history = unlitMiddle ? history : clipped;
        float2 centre = (float2(nearest) + 0.5 + frame.jitter + motion) / internalSize;
        // Only where something that moves changed the direct light. Elsewhere it is the jitter: some of its
        // phases miss a line thinner than an internal pixel, the clip drops it from the history, and the
        // next phase that hits it would flash.
        if (gParams.solid == 0 && unpackAges(gStorageTextures[gParams.dynamic][middle / int(gParams.lightingDivisor)].x).x > 0 &&
            onePlane(frame, depths, middle))
        {
            moved = movedLighting(centre, internalSize, exposureRatio, mean.x, deviation.x);
        }
        current = lerp(current, singleSum / singleWeights, moved);
    }
    historyLength = min(lerp(historyLength, 0.0, moved) + 1.0, gParams.maxHistory);
    float reactive = gStorageTextures[gParams.reactive][middle].r;
    float alpha = max(1.0 / historyLength, max(0.8 * reactive, moved));
    if (unlitMiddle && historyLength > 1.0)
    {
        // Another frame of the lighting grid lights this surface: until then the history stays, and no older.
        alpha *= kUnlitWeight;
        historyLength -= 1.0;
    }
    float currentWeight = alpha / (1.0 + lerp(luminance(current), 0.0, moved));
    float historyWeight = (1.0 - alpha) / (1.0 + lerp(luminance(history), 0.0, moved));
    float3 result = (current * currentWeight + history * historyWeight) / (currentWeight + historyWeight);
    if (!all(isfinite(result)))
    {
        // It would stay in the history, and spread through its filter.
        result = float3(0.0);
        historyLength = 0.0;
    }
    gStorageTextures[gParams.historyOut][id.xy] = float4(min(result, float3(6e4)), historyLength);
    if (gParams.output != kNoSignal)
    {
        gStorageTextures[gParams.output][id.xy] = float4(result / exposure, 1.0);
    }
}
