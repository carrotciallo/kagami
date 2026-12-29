// SPDX-License-Identifier: Apache-2.0
// The light that a froxel of fog_inject gathers from the emitters (docs/rendering.md §4.5).

import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/fog.slang";
import "common/lights.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/trace.slang";

static const uint kFogLampDraws = 8;
// Of a froxel with a short history, as when a lamp lights up: nothing averages what few draws miss.
static const uint kFogYoungLampDraws = 32;

// The light that a froxel gathers (fogInjectMain).
struct FogGather
{
    float3 soft;   // `camera` without the light of the shaft maps.
    float3 camera; // The incident radiance weighted by the albedo and the phase towards the camera, each sample L / q.
    float4 nee;    // The luminance of albedo times the NEE light projected onto bands 0 and 1.

    // `ls` at `p`, a point of the cell whose medium is `medium` at `mediumPoint`, with its shadow ray.
    [mutating]
    void add(FrameConstants* frame, LightSample ls, float3 p, FogMedium medium, float3 mediumPoint, float margin,
             float3 direction, bool shaft)
    {
        if (!ls.valid)
        {
            return;
        }
        float3 light = ls.value * shadowTransmittance(frame, p, ls.direction, ls.distance, ls.mirrorLight);
        float3 towards = fogScattering(frame, medium, mediumPoint, margin, dot(direction, ls.direction)) * light;
        camera += towards;
        soft += shaft ? float3(0.0) : towards;
        nee += luminance(medium.albedo * light) / (4.0 * kPi) * float4(3.0 * ls.direction, 1.0);
    }
};

// One of `draws` samples of the lamps and the sky, in proportion to its light at `p` (resampled importance
// sampling, Talbot 2005): its value stands for all, with one shadow ray. Half of a glowing mesh faces away and
// its light near by varies with 1/d^2: with one draw, a bright one lit the fog around a lamp for a second.
LightSample sampleLamps(FrameConstants* frame, EmitterMix mix, float3 p, uint draws, inout Random random)
{
    LightSample chosen = noLightSample();
    float sum = 0.0;
    float kept = 0.0;
    [loop]
    for (uint i = 0; i < draws; ++i)
    {
        uint kind;
        LightSample ls = sampleEmitters(frame, mix, p, float3(random.next(), random.next2()), kind);
        float weight = ls.valid ? luminance(ls.value) : 0.0;
        sum += weight;
        if (random.next() * sum < weight)
        {
            chosen = ls;
            kept = weight;
        }
    }
    chosen.value *= sum / (float(draws) * max(kept, 1e-30));
    return chosen;
}
