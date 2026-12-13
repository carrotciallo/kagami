// SPDX-License-Identifier: Apache-2.0
// Exponential-height fog (docs/rendering.md §3.3, §4.5): grey extinction
// sigma(y) = fogDensity * exp(-fogHeightFalloff * y) at world height y = cameraHeight + p.y.
// Along origin + t * direction the optical depth has the closed form
// tau(t) = sigma(origin) * t * (1 - exp(-a)) / a with a = fogHeightFalloff * direction.y * t.

import "kagami/shader_lib/scene.slang";
import "common/sampling.slang";

static const float kNoScatter = 3.0e38;

// (1 - exp(-x)) / x, with the series near 0 where the difference cancels.
float oneMinusExpRatio(float x)
{
    return abs(x) < 1e-2 ? 1.0 - x * (0.5 - x * (1.0 / 6.0 - x / 24.0)) : (1.0 - exp(-x)) / x;
}

// -log(1 - x) / x for x < 1, with the series near 0.
float negLogOneMinusRatio(float x)
{
    return abs(x) < 1e-2 ? 1.0 + x * (0.5 + x * (1.0 / 3.0 + x / 4.0)) : -log(1.0 - x) / x;
}

bool fogActive(FrameConstants* frame)
{
    return frame.fogDensity > 0.0;
}

float fogExtinctionAt(FrameConstants* frame, float3 p)
{
    return frame.fogDensity * exp(-frame.fogHeightFalloff * (frame.cameraHeight + p.y));
}

float fogTransmittance(FrameConstants* frame, float3 origin, float3 direction, float distance)
{
    if (!fogActive(frame))
    {
        return 1.0;
    }
    float a = frame.fogHeightFalloff * direction.y * distance;
    return exp(-fogExtinctionAt(frame, origin) * distance * oneMinusExpRatio(a));
}

// Distance to the next scattering event for uniform u, by inverting tau(t) = -log(1 - u);
// kNoScatter when the path leaves the medium (thinning upwards, its total depth is finite).
float fogFreeFlight(FrameConstants* frame, float3 origin, float3 direction, float u)
{
    float sigma = fogExtinctionAt(frame, origin);
    if (sigma <= 0.0)
    {
        return kNoScatter;
    }
    float depth = -log(1.0 - u);
    float x = depth * frame.fogHeightFalloff * direction.y / sigma;
    return x >= 1.0 ? kNoScatter : depth / sigma * negLogOneMinusRatio(x);
}

// Henyey-Greenstein phase function of the angle between propagation directions; 1/sr.
float hgPhase(float g, float cosTheta)
{
    float denom = 1.0 + g * g - 2.0 * g * cosTheta;
    return (1.0 - g * g) / (4.0 * kPi * denom * sqrt(denom));
}

// A direction with pdf hgPhase(g, dot(direction, result)).
float3 sampleHg(float g, float3 direction, float2 u)
{
    float cosTheta;
    if (abs(g) < 1e-3)
    {
        cosTheta = 1.0 - 2.0 * u.x;
    }
    else
    {
        float s = (1.0 - g * g) / (1.0 - g + 2.0 * g * u.x);
        cosTheta = clamp((1.0 + g * g - s * s) / (2.0 * g), -1.0, 1.0);
    }
    float sinTheta = sqrt(max(0.0, 1.0 - cosTheta * cosTheta));
    float phi = 2.0 * kPi * u.y;
    float3 t;
    float3 b;
    basis(direction, t, b);
    return normalize(t * (sinTheta * cos(phi)) + b * (sinTheta * sin(phi)) + direction * cosTheta);
}
