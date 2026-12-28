// SPDX-License-Identifier: Apache-2.0
// Denoiser back half (docs/rendering.md §6.2): dn_atrous (3×3 edge-aware À-Trous iteration with a
// per-pixel radius limit) and dn_compose (remodulation: signals times their demodulation factors,
// plus emission, aerial perspective and fog).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/atmosphere.slang";
import "common/fog.slang";
import "common/light_shafts.slang";
import "common/geometry.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/denoise.slang";
import "common/restir_di.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<DenoiseAtrousParams> gAtrous;
[[vk::push_constant]] ConstantBuffer<DenoiseComposeParams> gCompose;

static const float kLuminanceSigma = 4.0;
// Diffuse light also mixes over differences of up to this share of the light, within kDiffuseLuminanceSigma: with the
// narrow range alone the outliers of rays that found a sunlit patch kept apart, as blotches that stood on the wall for
// seconds, and the pixels along a crease stayed too dark. The edge of a shadow in it differs by more.
static const float kDiffuseContrast = 0.25;
static const float kDiffuseLuminanceSigma = 64.0;
static const float kDiffuseNormalPower = 64.0;
// Smoothest surface whose specular signal takes the wide steps too: from here on it comes from the
// GI ray, as noisy as the diffuse one (§5.3).
static const float kWideMinRoughness = 0.3;
static const float kCenterWeight = 0.25; // B3 3×3 kernel center

// Per-pixel radius limit in pixels (§6.2): the hit distance projected at the view depth for
// diffuse; for specular, the lobe's footprint hd · tan(half-angle) at the virtual depth. The GGX
// lobe half-angle is taken as atan(α).
float filterRadius(DnSurface s, float hd, bool specular)
{
    float depth = footprintDistance(gAtrous.frame, s.position);
    if (!specular)
    {
        return projectedPixels(gAtrous.frame, hd, depth);
    }
    float alpha = s.roughness * s.roughness;
    return projectedPixels(gAtrous.frame, hd * alpha, depth + hd);
}

float normalWeight(float3 n, float3 m, float roughness, bool specular)
{
    if (!specular)
    {
        return pow(saturate(dot(n, m)), kDiffuseNormalPower);
    }
    // Dot products of f16 normals lose precision near 1; squared chord length keeps the
    // small angles that matter on glossy spheres. Allow a one-pixel reconstruction floor.
    float alpha = roughness * roughness;
    return exp(-dot(n - m, n - m) / clamp(2.0 * alpha * alpha, 0.00065, 0.03125));
}

// One signal's À-Trous state and kernel-weighted variance estimate. The scratch targets
// store the standard deviation in w (dn_temporal: variances overflow f16); it is squared here.
struct AtrousSignal
{
    bool active;
    float4 center;
    float support;
    float3 sum;
    float variance;
    float weights;
    float kept; // Range-rejected weight, returned to the center
};

// Whether and how strongly `a` filters at this step follows from its signal's radius: the diffuse
// signal stops at it, the specular one fades out towards it, and direct light takes every step.
AtrousSignal atrousBegin(DnSurface center, uint source, float hd, uint2 pixel, int step, bool specular)
{
    AtrousSignal a;
    a.center = gStorageTextures[source][pixel];
    a.sum = float3(0.0);
    a.variance = 0.0;
    a.weights = kCenterWeight;
    a.kept = kCenterWeight;
    // §6.1 bypass: mirrors skip spatial filtering.
    float radius = max(filterRadius(center, hd, specular), 1.0);
    a.support = specular ? saturate(2.0 * radius / float(step) - 1.0) : 1.0;
    a.active = specular ? center.roughness >= kMirrorRoughness && a.support > 0.0 : float(step) <= radius;
    return a;
}

void atrousTap(inout AtrousSignal a, float4 tap, float w, float3 centerNormal, float3 tapNormal,
               float roughness, bool specular, bool direct = false)
{
    float normal = normalWeight(centerNormal, tapNormal, roughness, specular);
    float l = luminance(tap.rgb);
    float lc = luminance(a.center.rgb);
    // The range must be symmetric: a center-only test lets a dark pixel pull down a noisy neighbor
    // but rejects that neighbor in return. Direct light takes the smaller deviation of the two, so
    // that a noisy penumbra cannot wash out the umbra next to it.
    float deviation = direct ? min(a.center.a, tap.a) : max(a.center.a, tap.a);
    float scale = kLuminanceSigma * deviation + 1e-4;
    if (!specular && !direct)
    {
        scale = max(scale, min(kDiffuseLuminanceSigma * deviation, kDiffuseContrast * max(l, lc)));
    }
    float wg = w * normal * a.support;
    float wl = wg * exp(-abs(l - lc) / scale);
    a.sum += tap.rgb * wl;
    a.variance += tap.a * tap.a * wl * wl;
    a.weights += wg;
    a.kept += wg - wl;
}

// How far a pixel's specular light takes part in the wide steps. Smooth surfaces keep the shape of
// what they reflect, except of mirrors where noise hides it: a glossy floor that sees the lamps
// through a mirror ball finds one so rarely that the narrow steps leave dots.
float wideShare(DenoiseAtrousParams p, DnSurface s, uint2 pixel, float4 value)
{
    if (s.roughness >= kWideMinRoughness)
    {
        return 1.0;
    }
    float share = saturate(4.0 * (value.a / max(luminance(value.rgb), 1e-6) - p.smoothNoise));
    return share > 0.0 && signalMarked(p.emission, pixel, kSignalMirrored) ? share : 0.0;
}

float4 atrousEnd(AtrousSignal a, float strength)
{
    if (!a.active)
    {
        return a.center;
    }
    // Rejected weight goes to the center instead of being normalized away: with the symmetric range
    // weight every pair exchanges light without losing any, while normalizing kept only part of
    // each bright outlier (docs/rendering.md §6.2).
    float4 filtered = float4((a.sum + a.kept * a.center.rgb) / a.weights,
                             sqrt(a.variance + a.kept * a.kept * a.center.a * a.center.a) / a.weights);
    return lerp(a.center, filtered, strength);
}

// The 3×3 kernel tap offsets of iteration `step` and their B3-spline weights (center excluded).
static const int2 kTapOffsets[8] = { int2(-1, -1), int2(0, -1), int2(1, -1), int2(-1, 0),
                                     int2(1, 0),   int2(-1, 1), int2(0, 1),  int2(1, 1) };
static const float kTapWeights[8] = { 0.0625, 0.125, 0.0625, 0.125, 0.125, 0.0625, 0.125, 0.0625 };

// Filters `pixel` at step `p.step`. With `kWide` (steps from 8 on, which would smear shadow edges and
// glossy reflections of small emitters) that is the diffuse signal and, as far as wideShare lets it,
// the specular one; all three otherwise.
void atrousPixel<let kWide : bool>(DenoiseAtrousParams p, uint2 pixel)
{
    FrameConstants* frame = p.frame;
    if (any(pixel >= frame.extent))
    {
        return;
    }
    DnSurface center = currentGeometry(p.gbuffer, pixel);
    int step = int(p.step);
    float4 fast = gStorageTextures[p.fast][pixel];
    AtrousSignal d = atrousBegin(center, p.source.diffuse, fast.y, pixel, step, false);
    d.active = d.active && center.valid;
    AtrousSignal s = {};
    AtrousSignal e = {};
    if (!kWide || center.roughness >= kMirrorRoughness)
    {
        s = atrousBegin(center, p.source.specular, fast.w, pixel, step, true);
        if (kWide)
        {
            s.support = wideShare(p, center, pixel, s.center);
            s.active = s.support > 0.0;
        }
        s.active = s.active && center.valid;
    }
    if (!kWide)
    {
        e = atrousBegin(center, p.source.direct, kMaxHitDistance, pixel, step, false);
        e.active = center.valid;
    }
    if (kWide ? d.active || s.active : center.valid)
    {
        float invPlaneLimit = 1.0 / (kDnPlaneThreshold * footprintDistance(frame, center.position));
        for (int i = 0; i < 8; ++i)
        {
            int2 qi = int2(pixel) + kTapOffsets[i] * step;
            if (any(qi < 0) || any(qi >= int2(frame.extent)))
            {
                continue;
            }
            uint2 q = uint2(qi);
            DnSurface t = currentGeometry(p.gbuffer, q);
            float plane = abs(dot(center.normal, t.position - center.position));
            float w = t.valid ? kTapWeights[i] * exp(-plane * invPlaneLimit) : 0.0;
            if (w <= 0.0)
            {
                continue;
            }
            if (d.active)
            {
                atrousTap(d, gStorageTextures[p.source.diffuse][q], w, center.normal, t.normal, center.roughness, false);
            }
            if (!kWide)
            {
                atrousTap(e, gStorageTextures[p.source.direct][q], w, center.normal, t.normal, center.roughness, false,
                          true);
            }
            if (s.active && (!kWide || t.roughness >= kMirrorRoughness))
            {
                float4 tap = gStorageTextures[p.source.specular][q];
                // Both sides' shares, so that the exchange stays symmetric.
                float share = kWide ? wideShare(p, t, q, tap) : 1.0;
                atrousTap(s, tap, w * share, center.normal, t.normal, center.roughness, true);
            }
        }
    }
    gStorageTextures[p.target.diffuse][pixel] = atrousEnd(d, p.strength);
    if (!kWide || center.roughness >= kMirrorRoughness)
    {
        // An even number of wide steps returns to the narrow ones' target, which keeps the mirrors.
        gStorageTextures[p.target.specular][pixel] = atrousEnd(s, p.strength);
    }
    if (!kWide)
    {
        gStorageTextures[p.target.direct][pixel] = atrousEnd(e, p.strength);
    }
}

[shader("compute")]
[numthreads(8, 8, 1)]
void dnAtrousMain(uint3 id : SV_DispatchThreadID)
{
    atrousPixel<false>(gAtrous, id.xy);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void dnAtrousWideMain(uint3 id : SV_DispatchThreadID)
{
    atrousPixel<true>(gAtrous, id.xy);
}

float3 composeDenoised(FrameConstants* frame, uint2 pixel, float distance, float3 radiance)
{
    float2 uv = (float2(pixel) + 0.5) / float2(frame.extent);
    if (distance > 0.0 && (frame.flags & kFrameAtmosphere) != 0)
    {
        radiance = applyAerialPerspective(frame.sky, uv, distance, radiance);
    }
    float3 direction = cameraRay(frame, float2(pixel) + 0.5);
    radiance = applyFroxelFog(frame, uv, direction, distance > 0.0 ? distance : kSkyDistance, radiance);
    return radiance;
}

// dn_compose: the filtered signals times their demodulation factors, plus emission, aerial
// perspective and the froxel fog. TAAU smooths what noise is left.
[shader("compute")]
[numthreads(8, 8, 1)]
void dnComposeMain(uint3 id : SV_DispatchThreadID)
{
    DenoiseComposeParams p = gCompose;
    if (any(id.xy >= p.frame.extent))
    {
        return;
    }
    float3 radiance = remodulate(p.signals, id.xy, gStorageTextures[p.filtered.diffuse][id.xy].rgb,
                                 gStorageTextures[p.filtered.specular][id.xy].rgb,
                                 gStorageTextures[p.filtered.direct][id.xy].rgb, p.frame.exposure);
    float distance = gStorageTextures[p.gbuffer.position][id.xy].w;
    radiance = composeDenoised(p.frame, id.xy, distance, radiance);
    if ((p.frame.flags & kFrameLightShafts) != 0)
    {
        float2 pixel = float2(id.xy) + 0.5;
        // The upscaler averages the noise of long steps, but drops its history where direct light moves.
        bool averaged = any(p.frame.jitter != 0.0) && unpackAges(gStorageTextures[p.dynamic][id.xy].x).x == 0;
        radiance += lightShafts(p.frame, p.shafts, cameraRayOrigin(p.frame, pixel), cameraRay(p.frame, pixel),
                                distance > 0.0 ? distance : kSkyDistance, averaged ? 2.0 * kShaftStep : kShaftStep,
                                shaftOffset(p.frame, id.xy));
    }
    // For TAAU: 0 where `motion` may be that of a mirror's image (dn_temporal).
    bool image = any(p.frame.jitter != 0.0) &&
                 showsImage(p.signals.diffuseAlbedo, p.signals.specularAlbedo, id.xy,
                            gStorageTextures[p.gbuffer.normal][id.xy].w);
    gStorageTextures[p.radiance][id.xy] = float4(radiance, image ? 0.0 : 1.0);
}
