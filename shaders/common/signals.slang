// SPDX-License-Identifier: Apache-2.0
// Demodulated lighting signals (docs/rendering.md §6.1): stage 4 divides each lobe's radiance by
// the stored demodulation factor and the denoiser's remodulate multiplies by the same value.
// Values are pre-exposed (radiance * exposure) to stay inside the f16 range.
import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";

static const float kMinHitDistance = 1e-3;
// Directional lights, the sky and misses: reprojected by direction only.
static const float kMaxHitDistance = 1e4;
// Below the f16 maximum (65504): a mis-exposed spike saturates instead of becoming infinite.
static const float kMaxSignal = 6.0e4;

float clampHitDistance(float d)
{
    return clamp(d, kMinHitDistance, kMaxHitDistance);
}

// Adds `value` (radiance, not yet exposed) to one signal. The hit distance follows the dominant
// contributor: it is replaced when this contribution outweighs everything accumulated so far.
void addSignal(uint signal, uint albedo, uint2 pixel, float3 value, float hitDistance, float exposure)
{
    if (all(value <= 0.0))
    {
        return;
    }
    float4 current = gStorageTextures[signal][pixel];
    float3 add = value * exposure / gStorageTextures[albedo][pixel].rgb;
    float distance = luminance(add) > luminance(current.rgb) ? clampHitDistance(hitDistance) : current.a;
    gStorageTextures[signal][pixel] = float4(min(current.rgb + add, float3(kMaxSignal)), distance);
}

void addDiffuse(SignalSlots s, uint2 pixel, float3 value, float hitDistance, float exposure)
{
    addSignal(s.diffuse, s.diffuseAlbedo, pixel, value, hitDistance, exposure);
}

void addSpecular(SignalSlots s, uint2 pixel, float3 value, float hitDistance, float exposure)
{
    addSignal(s.specular, s.specularAlbedo, pixel, value, hitDistance, exposure);
}

// Direct lighting (di_reuse, the signal's only writer): the lobes share one signal over the sum of
// their demodulation factors.
void addDirect(SignalSlots s, uint2 pixel, float3 value, float exposure)
{
    float3 albedo = gStorageTextures[s.diffuseAlbedo][pixel].rgb + gStorageTextures[s.specularAlbedo][pixel].rgb;
    gStorageTextures[s.direct][pixel] = float4(min(value * exposure / albedo, float3(kMaxSignal)), 0.0);
}

// Marks the pixel's lighting as changing through a moving instance (SignalSlots::emission w): the
// denoiser keeps its histories responsive there (docs/rendering.md §6.2).
void markDynamic(SignalSlots s, uint2 pixel)
{
    float4 e = gStorageTextures[s.emission][pixel];
    gStorageTextures[s.emission][pixel] = float4(e.rgb, 1.0);
}

// Remodulated radiance (not exposed back): diffuse * diffuseAlbedo + specular * specularAlbedo +
// emission, from signal values `diffuse` and `specular`.
float3 remodulate(SignalSlots s, uint2 pixel, float3 diffuse, float3 specular, float3 direct, float exposure)
{
    float3 sum = (diffuse + direct) * gStorageTextures[s.diffuseAlbedo][pixel].rgb +
                 (specular + direct) * gStorageTextures[s.specularAlbedo][pixel].rgb +
                 gStorageTextures[s.emission][pixel].rgb;
    return sum / exposure;
}
