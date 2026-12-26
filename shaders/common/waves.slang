// SPDX-License-Identifier: Apache-2.0
// Moving waves on level surfaces (docs/rendering.md §9.7): a sum of plane waves of deep water, whose
// slopes turn the shading normal.

import "kagami/shader_lib/scene.slang";
import "common/geometry.slang";
import "common/sampling.slang";

static const uint kWaves = 10;
static const float kWaveRatio = 0.75; // Of the length of each wave to the one before it.
static const float kWaveTurn = 2.39996; // Radians between their directions: the golden angle.
static const float kGravity = 9.81;

// Turns `normal` by the waves at `s`. Those shorter than a pixel, seen from the camera, fade from the
// normal into the roughness, which keeps their glitter without its noise. Returns the RMS angle by which
// those that show have turned the normal since the previous frame.
float addWaves(FrameConstants* frame, Surface s, float slope, float longest, inout float3 normal,
               inout float roughness)
{
    float level = s.geometricNormal.y;
    if (abs(level) < 0.01)
    {
        return 0.0;
    }
    float2 at = s.position.xz + frame.waveOrigin;
    float slant = max(abs(dot(s.normal, directionToViewer(frame, s.position))), 0.05);
    float pixel = pixelSizeAt(frame, float2(frame.extent) * 0.5, s.position) / slant;
    // Whole numbers of waves and swings fit in the period of position and time.
    float unit = 2.0 * kPi / kWavePeriod;
    float amplitude = slope * sqrt(2.0 / float(kWaves)); // Each has the same share of the slope.
    float size = longest;
    float2 gradient = float2(0.0);
    float hidden = 0.0; // Variance of the slope of the waves that faded.
    float turned = 0.0; // Variance of the change of slope since the previous frame.
    for (uint i = 0; i < kWaves; ++i)
    {
        float angle = kWaveTurn * float(i);
        float2 k = round(float2(cos(angle), sin(angle)) * (kWavePeriod / size));
        float magnitude = unit * max(length(k), 1.0);
        float swings = round(sqrt(kGravity * magnitude) / unit);
        float2 turns = frac(k * at / kWavePeriod);
        float phase = turns.x + turns.y - frac(swings * frame.waveTime / kWavePeriod);
        float across = magnitude * pixel;
        float shown = exp(-0.125 * across * across);
        gradient += k * (unit / magnitude) * (amplitude * shown *
                    cos(2.0 * kPi * (phase + 0.618034 * float(i * i))));
        hidden += 0.5 * amplitude * amplitude * (1.0 - shown * shown);
        float change = amplitude * shown * swings * unit * frame.waveStep;
        turned += 0.5 * change * change;
        size *= kWaveRatio;
    }
    normal = normalize(normal - float3(gradient.x, 0.0, gradient.y) * level);
    normal = dot(normal, s.geometricNormal) > 0.0 ? normal : s.geometricNormal;
    // GGX: the variance of the slope along one axis is about alpha^2 / 2, and half of `hidden`.
    float alpha = roughness * roughness;
    roughness = saturate(sqrt(sqrt(alpha * alpha + hidden)));
    return sqrt(turned);
}
