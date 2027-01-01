// SPDX-License-Identifier: Apache-2.0
// Temporal anti-aliasing and upscaling, internal to native, of images without light or noise: the
// albedo that the network's light is multiplied by, and the solid view (docs/rendering.md §7.2). Per
// native pixel:
//   1. Current sample: Gaussian reconstruction from the 3x3 jittered internal samples around the
//      pixel's position, sigma 0.4 native pixels (calibrated on gate T: a sigma fixed in internal
//      pixels blurs low scales and aliases at 1.0).
//   2. History: motion of the closest sample in the 3x3, glass included (sky pixels reproject their view
//      direction), then a 5-tap Catmull-Rom history fetch.
//   3. Rectification: YCoCg variance clip, gamma 1.0, 1.25 once the history exceeds 8 frames, within the
//      range of the samples.
//   4. Blend: alpha = max(1 / historyLength, 0.8 * reactive) with the anti-flicker weight 1 / (1 + Y) on
//      each side.
// The history holds rgb and the history length; a pixel whose history falls off-screen restarts.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/signals.slang"; // kNoSignal

[[vk::push_constant]] ConstantBuffer<TaauParams> gParams;

static const float kSigma = 0.4; // Native pixels.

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
    return gSampledTextures[gParams.historyIn].SampleLevel(gSamplers[gParams.frame.clampSampler], uv, 0.0).rgb;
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
    // Weights of the columns and rows, whose products are the Gaussian's.
    int2 last = int2(frame.extent) - 1;
    float3x2 offsets;
    for (int i = 0; i < 3; ++i)
    {
        offsets[i] = float2(clamp(nearest + i - 1, int2(0), last)) + 0.5 + frame.jitter - q;
    }
    float3x2 w = exp(-offsets * offsets / (2.0 * sigma * sigma));
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 p = clamp(nearest + int2(dx, dy), int2(0), last);
            float3 c = gStorageTextures[gParams.radiance][p].rgb;
            float weight = w[dx + 1].x * w[dy + 1].y;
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

    float historyLength = 0.0;
    float3 history = float3(0.0);
    if (gParams.historyValid != 0 && all(previous >= 0.0) && all(previous < nativeSize))
    {
        historyLength = gSampledTextures[gParams.historyIn].Load(int3(int2(previous), 0)).a;
        history = catmullRom(previous, nativeSize);
    }
    if (historyLength > 0.0)
    {
        float3 mean = m1 / 9.0;
        float3 deviation = sqrt(max(m2 / 9.0 - mean * mean, float3(0.0)));
        float gamma = historyLength > 8.0 ? 1.25 : 1.0;
        // Within the samples' range too: beside a hard edge the box reaches past both of its sides, and
        // kept the overshoot of the Catmull-Rom history as a line of dark dots.
        float3 low = max(mean - gamma * deviation, lowest);
        float3 high = min(mean + gamma * deviation, highest);
        history = fromYCoCg(clipToBox(toYCoCg(history), 0.5 * (low + high), 0.5 * (high - low)));
    }
    historyLength = min(historyLength + 1.0, gParams.maxHistory);
    float reactive = gStorageTextures[gParams.reactive][clamp(nearest, int2(0), last)].r;
    float alpha = max(1.0 / historyLength, 0.8 * reactive);
    float currentWeight = alpha / (1.0 + luminance(current));
    float historyWeight = (1.0 - alpha) / (1.0 + luminance(history));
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
        gStorageTextures[gParams.output][id.xy] = float4(result, 1.0);
    }
}
