// SPDX-License-Identifier: Apache-2.0
// Stylized shading models (docs/rfc/0003-stylized-lighting.md §3.2, §3.3). A model turns the
// analytic key light and its denoised, ray-traced visibility into the light a toon surface sends to
// the camera; all other light on the surface stays physical (docs/rendering.md §4.6).

import "kagami/shader_lib/scene.slang";
import "common/lights.slang";
import "common/sampling.slang";

// Whether `instance` is shaded by its toon model: the frame needs a key light for that.
bool toonShaded(FrameConstants* frame, uint instance)
{
    return frame.toonKey != kNoToonKey &&
           (frame.materials[frame.instances[instance].material].flags & kMaterialToon) != 0;
}

// The key light as its analytic center sees `p`: an area light spreads only its shadow.
struct ToonKey
{
    float3 direction;  // Unit, towards the light.
    float distance;
    float3 irradiance; // At normal incidence, unshadowed.
};

ToonKey toonKeyAt(LightRecord light, float3 p)
{
    ToonKey k;
    if (light.type == kLightDirectional)
    {
        k.direction = -light.direction;
        k.distance = 1e30;
        k.irradiance = light.color * light.intensity;
        return k;
    }
    float3 toLight = light.position - p;
    float d2 = max(dot(toLight, toLight), 1e-12);
    k.distance = sqrt(d2);
    k.direction = toLight / k.distance;
    k.irradiance = light.color * spotEmission(light, -k.direction) * (light.intensity / d2);
    return k;
}

// Integral of saturate((x - lo) / (hi - lo)) from -infinity to `x`.
float rampIntegral(float x, float lo, float hi)
{
    if (x <= lo)
    {
        return 0.0;
    }
    return x >= hi ? x - 0.5 * (lo + hi) : (x - lo) * (x - lo) / (2.0 * (hi - lo));
}

// The ramp from 0 at `lo` to 1 at `hi`, averaged over a pixel that spans `footprint` around `x`: a
// hard edge stays one pixel wide at any distance.
float filteredRamp(float x, float lo, float hi, float footprint)
{
    if (footprint < 1e-3)
    {
        return hi > lo ? saturate((x - lo) / (hi - lo)) : (x >= lo ? 1.0 : 0.0);
    }
    return saturate((rampIntegral(x + 0.5 * footprint, lo, hi) - rampIntegral(x - 0.5 * footprint, lo, hi)) / footprint);
}

struct ToonInputs
{
    float3 baseColor;  // Linear Rec.2020, as every color here; metals have no diffuse color.
    float3 shadeColor;
    float3 rimColor;
    float shadingShift; // With its texture applied.
    float shadowMask;   // 1 where no shadow is painted.
    float3 normal;
    float3 v;           // Unit, towards the camera.
    float visibility;   // Denoised, [0, 1].
    float footprint;    // Change of dot(normal, key direction) across the pixel.
};

// Generic model, the MToon 1.0 import target: a ramp over N·L between the shade and the base color,
// limited by the shadow, plus the parametric rim. Radiance per unit of key irradiance.
float3 shadeGeneric(ToonRecord t, ToonInputs i, float3 keyDirection)
{
    float x = dot(i.normal, keyDirection) + i.shadingShift;
    float ramp = filteredRamp(x, t.shadingToony - 1.0, 1.0 - t.shadingToony, i.footprint);
    float lit = min(min(i.shadowMask, ramp), i.visibility);
    float fresnel = pow(saturate(1.0 - dot(i.normal, i.v) + t.rimLift), max(t.rimFresnelPower, 1e-5));
    float3 rim = i.rimColor * (fresnel * lerp(1.0, lit, t.rimLightingMix));
    return (lerp(i.shadeColor, i.baseColor, lit) + rim) / kPi;
}
