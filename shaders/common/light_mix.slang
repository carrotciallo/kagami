// SPDX-License-Identifier: Apache-2.0
// Learned light selection of secondary vertices (docs/rendering.md §4.1). A world cell keeps the mean
// light each emitter group (directional lights, sky, finite emitters) sends its surfaces, shadows
// included, and NEE picks the group in proportion: in a room the sun does not reach, samples go to
// the lamps. The values only steer the selection, which divides by its own probability, so races,
// hash collisions and stale cells cost noise, never bias. No group falls below kMixFloor of its
// frame-wide probability: a door that opens is noticed.

import "kagami/shader_lib/scene.slang";
import "common/emitters.slang";
import "common/radiance_cache.slang";

static const uint kMixLevel = 2;      // Coarser than the radiance cache's cells: more samples each.
static const uint kNoMixCell = 0xFFFFFFFF; // learnMix ignores it.
static const float kMixFloor = 0.25;
static const float kMixAlpha = 1.0 / 16.0;
// A group's code: 0 before its first sample, else the log2 of its mean in kMixSteps steps a stop.
static const uint kMixCodeMax = 1023;
static const float kMixSteps = 20.0;
static const float kMixMinLog = -20.0;

uint mixCell(FrameConstants* frame, float3 p, float3 n)
{
    return cacheKeyAtLevel(frame, p, n, cacheBaseLevel(frame, p) + kMixLevel).slot & (kLightMixCells - 1);
}

float mixDecode(uint code)
{
    return code > 1 ? exp2(float(code) / kMixSteps + kMixMinLog) : 0.0;
}

uint mixEncode(float value)
{
    return uint(clamp(round((log2(max(value, 1e-30)) - kMixMinLog) * kMixSteps), 1.0, float(kMixCodeMax)));
}

// The selection probabilities of `cell`: the frame's until each group present has a sample.
EmitterMix learnedMix(FrameConstants* frame, uint cell)
{
    EmitterMix all = frameMix(frame);
    uint packed = frame.lightMix[cell];
    uint3 code = uint3(packed & kMixCodeMax, (packed >> 10) & kMixCodeMax, packed >> 20);
    float3 base = float3(all.directional, all.sky, all.finite);
    float3 mean = float3(mixDecode(code.x), mixDecode(code.y), mixDecode(code.z)) * select(base > 0.0, 1.0, 0.0);
    float sum = mean.x + mean.y + mean.z;
    if (any(base > 0.0 && code == 0) || !(sum > 0.0))
    {
        return all;
    }
    float3 p = lerp(mean / sum, base, kMixFloor);
    EmitterMix mix;
    mix.directional = p.x;
    mix.sky = p.y;
    mix.finite = p.z;
    return mix;
}

// Adds a sample of `group` (0 directional, 1 sky, 2 finite) to `cell`: the light it brought,
// `reached`, and would have brought without shadows. The first sample starts from the latter, so
// that a group is not given up after one shadowed ray.
void learnMix(FrameConstants* frame, uint cell, uint group, float reached, float unshadowed)
{
    if (cell == kNoMixCell)
    {
        return;
    }
    uint packed = frame.lightMix[cell];
    uint shift = 10 * group;
    uint code = (packed >> shift) & kMixCodeMax;
    float mean = lerp(code == 0 ? unshadowed : mixDecode(code), reached, kMixAlpha);
    uint next = (packed & ~(kMixCodeMax << shift)) | (mixEncode(mean) << shift);
    if (next != packed)
    {
        frame.lightMix[cell] = next;
    }
}
