// SPDX-License-Identifier: Apache-2.0
// Demodulated light (docs/rendering.md §6.1): the lighting passes divide each lobe's radiance by the
// stored albedo of the pixel and light_compose multiplies by the same value.
// Values are pre-exposed (radiance * exposure) to stay inside the f16 range.
import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";

// Below the f16 maximum (65504): a mis-exposed spike saturates instead of becoming infinite.
static const float kMaxSignal = 6.0e4;

// Adds `value` (radiance, not yet exposed) to the specular light, whose only writer the pass is. `shows`: 1 where
// SpecTraceParams::image holds what a mirror shows.
void addSpecular(SignalSlots s, uint2 pixel, float3 value, float exposure, float shows)
{
    float3 light = value * exposure / gStorageTextures[s.specularAlbedo][pixel].rgb;
    gStorageTextures[s.specular][pixel] = float4(min(light, float3(kMaxSignal)), shows);
}

void addEmission(SignalSlots s, uint2 pixel, float3 value, float exposure)
{
    float3 light = gStorageTextures[s.emission][pixel].rgb + value * exposure;
    gStorageTextures[s.emission][pixel] = float4(min(light, float3(kMaxSignal)), 0.0);
}

// What a pixel reflects of the light that reaches it.
float3 pixelTint(SignalSlots s, uint2 pixel)
{
    return gStorageTextures[s.diffuseAlbedo][pixel].rgb + gStorageTextures[s.specularAlbedo][pixel].rgb;
}

// The same for the lobes that indirect light comes to through gi_trace: the smooth ones have spec_trace (§5.3).
float3 indirectTint(SignalSlots s, uint2 pixel)
{
    float4 specular = gStorageTextures[s.specularAlbedo][pixel];
    return gStorageTextures[s.diffuseAlbedo][pixel].rgb + specular.rgb * specular.a;
}

// Direct and subsurface light: the lobes share one signal over the sum of their albedos.
void addDirect(SignalSlots s, uint2 pixel, float3 value, float exposure)
{
    float3 light = gStorageTextures[s.direct][pixel].rgb + value * exposure / pixelTint(s, pixel);
    gStorageTextures[s.direct][pixel] = float4(min(light, float3(kMaxSignal)), 0.0);
}

// The radiance of a pixel (not exposed back) that `indirect` lights besides its signals: light as on a
// white surface, exposed.
float3 remodulate(SignalSlots s, uint2 pixel, float3 indirect, float exposure)
{
    float3 sum = indirect * indirectTint(s, pixel) + gStorageTextures[s.direct][pixel].rgb * pixelTint(s, pixel) +
                 gStorageTextures[s.specular][pixel].rgb * gStorageTextures[s.specularAlbedo][pixel].rgb +
                 gStorageTextures[s.emission][pixel].rgb;
    return sum / exposure;
}

// The tint of what sends out `light` itself, exposed. What is left for the network is to be like the light beside it, or
// the edge between both becomes a dark or a white line: 1 for a sky by day, less for a dark one, and less again for
// lamps, whose walls are darker the brighter they are against them.
// `shine`: SignalSlots::emission. That of a toon surface (a > 0) has no noise, and the network would let its bands lag
// behind a light that moves: it gets the same light from all of it.
float3 shineTint(float4 shine)
{
    float l = max(luminance(shine.rgb), 1e-6);
    float light = l < 1.0 ? max(sqrt(l), 0.04) : max(pow(l, -0.25), 0.3);
    return shine.rgb / (shine.a > 0.0 ? kToonLight : light);
}

// How taau keeps its history. Mixed as light, an edge of a lamp is either the lamp or the wall, and breaks into dots as
// it moves; mixed as the fourth root it is smooth, and the lamp keeps 99 % of its light. Below 1 this is nearly linear:
// the root alone made what is white before black narrower.
float3 historyFromTint(float3 tint)
{
    return sqrt(sqrt(1.0 + max(tint, float3(0.0)))) - 1.0;
}

float3 tintFromHistory(float3 history)
{
    float3 root = (1.0 + history) * (1.0 + history);
    return root * root - 1.0;
}

static const float kToonLight = 0.1; // Little, as the surface may get no other light.
