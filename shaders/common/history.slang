// SPDX-License-Identifier: Apache-2.0
// Fetches from images of earlier frames.

import "kagami/shader_lib/bindless.slang";

float3 historyTap(uint slot, uint sampler, float2 uv)
{
    return gSampledTextures[slot].SampleLevel(gSamplers[sampler], uv, 0.0).rgb;
}

// 5-tap Catmull-Rom through bilinear taps (Jimenez 2016); `p` in pixels of the history in sampled slot `slot`.
float3 catmullRom(uint slot, uint sampler, float2 p, float2 size)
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
    float3 sum = historyTap(slot, sampler, float2(p12.x, p0.y)) * (w12.x * w0.y) +
                 historyTap(slot, sampler, float2(p0.x, p12.y)) * (w0.x * w12.y) +
                 historyTap(slot, sampler, p12) * (w12.x * w12.y) +
                 historyTap(slot, sampler, float2(p3.x, p12.y)) * (w3.x * w12.y) +
                 historyTap(slot, sampler, float2(p12.x, p3.y)) * (w12.x * w3.y);
    float weight = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return max(sum / weight, float3(0.0));
}

// Whether the history at position `previous` shows another surface than the one at `pixel`, which something has
// uncovered: none of the pixels around it was as far away. The sampled slots hold distances along the view, 0 for the
// sky and negative for images in glass and mirrors. `motion`: of the pixel, z: change of its distance.
static const float kSameDistance = 0.05;

bool uncovered(uint distances, uint distancesBefore, int2 pixel, int2 previous, int2 extent, float3 motion)
{
    float distance = gSampledTextures[distances].Load(int3(pixel, 0)).x;
    // What does not move may be thin and missed by the samples of some frames, but hides nothing behind it.
    bool still = dot(motion.xy, motion.xy) < 0.25;
    int2 center = clamp(previous, int2(0), extent - 1);
    if (distance == 0.0)
    {
        // Sky uncovered when a foreground lamp, wire or object moves away.
        if (!still && gSampledTextures[distancesBefore].Load(int3(center, 0)).x != 0.0)
        {
            return true;
        }
        for (int i = 0; i < 9; ++i)
        {
            int2 p = clamp(previous + int2(i % 3, i / 3) - 1, int2(0), extent - 1);
            if (gSampledTextures[distancesBefore].Load(int3(p, 0)).x == 0.0)
            {
                return false;
            }
        }
        return true;
    }
    if (distance < 0.0)
    {
        // Glass or mirror uncovered from behind a nearer opaque occluder (e.g. wooden door mullions while walking).
        // Ignore background opaque surfaces behind thin glass rims (there > -distance) so moving wine glasses keep
        // their temporal history instead of resetting every frame.
        if (still)
        {
            return false;
        }
        float glassDist = -distance;
        for (int i = 0; i < 4; ++i)
        {
            int2 p = clamp(center + int2(i & 1, i >> 1) - 1, int2(0), extent - 1);
            float there = gSampledTextures[distancesBefore].Load(int3(p, 0)).x;
            if (there > 0.0 && there < glassDist * 1.005)
            {
                return true;
            }
        }
        return false;
    }
    float before = distance + motion.z;
    float centerThere = abs(gSampledTextures[distancesBefore].Load(int3(center, 0)).x);
    if (!still && centerThere > 0.0 && centerThere < before * (1.0 - kSameDistance))
    {
        return true;
    }
    float least = 1e30;
    bool nearer = true;
    for (int i = 0; i < 9; ++i)
    {
        int2 p = clamp(previous + int2(i % 3, i / 3) - 1, int2(0), extent - 1);
        float there = abs(gSampledTextures[distancesBefore].Load(int3(p, 0)).x);
        least = min(least, abs(there - before));
        nearer = nearer && there > 0.0 && there < before;
    }
    return least > kSameDistance * before && (!still || nearer);
}
