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

// Direct and subsurface light: the lobes share one signal over the sum of their albedos. Its alpha is packWay()
// (common/light_way.slang) of the direction that most of the direct light comes from, 0 for none.
void addDirect(SignalSlots s, uint2 pixel, float3 value, float exposure, float way = 0.0)
{
    float4 before = gStorageTextures[s.direct][pixel];
    float3 light = before.rgb + value * exposure / pixelTint(s, pixel);
    gStorageTextures[s.direct][pixel] = float4(min(light, float3(kMaxSignal)), max(before.a, way));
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

// How taau keeps its history: about as a display shows it. Mixed as light, or as its root, a pixel with a tenth of a lamp
// is as white as the lamp, and the lamp's edge a staircase. Above kTintKnee it is a logarithm of the same slope, as the
// light of a lamp has to come back.
static const float kTintWhite = 4.0;
static const float kTintKnee = 24.0;
static const float kTintTop = kTintKnee / (1.0 + kTintKnee / kTintWhite);
static const float kTintSlope = kTintKnee / ((1.0 + kTintKnee / kTintWhite) * (1.0 + kTintKnee / kTintWhite));

float3 historyFromTint(float3 tint)
{
    tint = max(tint, float3(0.0));
    return select(tint < kTintKnee, tint / (1.0 + tint / kTintWhite),
                  kTintTop + kTintSlope * log(max(tint, float3(kTintKnee)) / kTintKnee));
}

float3 tintFromHistory(float3 history)
{
    return select(history < kTintTop, history / (1.0 - min(history, float3(kTintTop)) / kTintWhite),
                  kTintKnee * exp((max(history, float3(kTintTop)) - kTintTop) / kTintSlope));
}

static const float kToonLight = 0.1; // Little, as the surface may get no other light.
