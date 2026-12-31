// SPDX-License-Identifier: Apache-2.0
// Demodulated lighting signals (docs/rendering.md §6.1): stage 4 divides each lobe's radiance by
// the stored demodulation factor and the denoiser's remodulate multiplies by the same value.
// Values are pre-exposed (radiance * exposure) to stay inside the f16 range.
import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";

// Alpha of the composed radiance where the lighting grid lit no surface like that of the pixel (dn_compose).
static const float kUnlitSample = 0.5;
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

// What a pixel reflects of the light that reaches it.
float3 pixelTint(SignalSlots s, uint2 pixel)
{
    return gStorageTextures[s.diffuseAlbedo][pixel].rgb + gStorageTextures[s.specularAlbedo][pixel].rgb;
}

void addSpecular(SignalSlots s, uint2 pixel, float3 value, float hitDistance, float exposure)
{
    addSignal(s.specular, s.specularAlbedo, pixel, value, hitDistance, exposure);
}

// The directional lights and mirror lights whose narrow shadow edges dn_temporal keeps sharp: as many codes
// of two bits as a float16 holds.
static const uint kShadowLights = 5;

// The shadow of light `index`: 0 where it shines, else 1 to 3, for a penumbra `width` pixels wide there: 3 where
// the edge is sharper than the denoiser would keep it.
uint shadowCode(uint index, float width)
{
    uint code = width < 2.25 ? 3 : width < 3.75 ? 2 : 1;
    return index < kShadowLights ? code << (2 * index) : 0;
}

// Direct lighting (di_reuse, the signal's only writer): the lobes share one signal over the sum of
// their demodulation factors. Its w holds `shadows`, the shadowCode of the first kShadowLights lights.
void addDirect(SignalSlots s, uint2 pixel, float3 value, uint shadows, float exposure)
{
    float3 albedo = gStorageTextures[s.diffuseAlbedo][pixel].rgb + gStorageTextures[s.specularAlbedo][pixel].rgb;
    gStorageTextures[s.direct][pixel] = float4(min(value * exposure / albedo, float3(kMaxSignal)), float(shadows));
}

// Marks for the denoiser (docs/rendering.md §6.2), a bit set in SignalSlots::marks.
static const uint kSignalDynamicIndirect = 1; // A GI ray met a moving instance: histories stay responsive.
static const uint kSignalMirrored = 2; // A glossy reflection shows a mirror, whose own image is noisy.
static const uint kSignalDynamicDirect = 4; // A shadow ray did, or an emitter changed.
static const uint kSignalMovingEmitter = 8; // The light comes, unblocked, from an emitter that moves.
static const uint kSignalUncovered = 16; // What blocked the light in the previous frame has moved.
static const uint kSignalBrightened = 32; // The light of a moving emitter outshines what the pixel held before.

// `marks`: SignalSlots::marks, one word per pixel. Passes that run at the same time mark the same pixels.
void markSignal(FrameConstants* frame, uint* marks, uint2 pixel, uint mark)
{
    InterlockedOr(marks[pixel.y * frame.extent.x + pixel.x], mark);
}

uint signalMarks(FrameConstants* frame, uint* marks, uint2 pixel)
{
    return marks[pixel.y * frame.extent.x + pixel.x];
}

bool signalMarked(FrameConstants* frame, uint* marks, uint2 pixel, uint mark)
{
    return (signalMarks(frame, marks, pixel) & mark) != 0;
}

// How much of SignalSlots::direct comes from directional lights, 0 to 1 in 32 steps, above the marks.
static const uint kShareShift = 6;
static const float kShareSteps = 31.0;

void setDirectionalShare(FrameConstants* frame, uint* marks, uint2 pixel, float share)
{
    markSignal(frame, marks, pixel, uint(round(saturate(share) * kShareSteps)) << kShareShift);
}

float directionalShare(FrameConstants* frame, uint* marks, uint2 pixel)
{
    return float(signalMarks(frame, marks, pixel) >> kShareShift) / kShareSteps;
}

// The ages that dn_dynamic keeps in an R8Unorm texture: how many more frames the direct (x) and the indirect
// light (y) of a pixel count as dynamic, 0 to kDynamicFrames, four bits each. The texel is 0 when both are.
static const uint kDynamicFrames = 8; // After the last mark.
// Light that a mover has just uncovered, or that has just come on or gone out: the history starts over, for this frame alone.
static const uint kUncoveredAge = 9;
// A direct age above both, up to this, falls to 0 past them: only light from a moving emitter changes there,
// smoothly, and no shadow edge passes.
static const uint kSmoothFrames = 15;

bool shadowsMove(uint directAge)
{
    return directAge > 0 && directAge <= kDynamicFrames;
}

float packAges(uint2 ages)
{
    return float(ages.x | (ages.y << 4)) / 255.0;
}

uint2 unpackAges(float texel)
{
    uint ages = uint(round(texel * 255.0));
    return uint2(ages & 15, ages >> 4);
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
