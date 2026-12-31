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
import "common/pixel_samples.slang";
import "common/pixel_pick.slang";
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
AtrousSignal atrousBegin(FilterGuide center, uint source, float radius, uint2 pixel, int step, bool specular)
{
    AtrousSignal a;
    a.center = gStorageTextures[source][pixel];
    a.sum = float3(0.0);
    a.variance = 0.0;
    a.weights = kCenterWeight;
    a.kept = kCenterWeight;
    // §6.1 bypass: mirrors skip spatial filtering.
    a.support = specular ? saturate(2.0 * radius / float(step) - 1.0) : 1.0;
    a.active = specular ? center.roughness >= kMirrorRoughness && a.support > 0.0 : float(step) <= radius;
    return a;
}

// Returns the weight of the tap in the sum.
float atrousTap(inout AtrousSignal a, float4 tap, float w, float3 centerNormal, float3 tapNormal,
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
    return wl;
}

// How far a pixel's specular light takes part in the wide steps. Smooth surfaces keep the shape of
// what they reflect, except of mirrors where noise hides it: a glossy floor that sees the lamps
// through a mirror ball finds one so rarely that the narrow steps leave dots.
float wideShare(DenoiseAtrousParams p, FilterGuide s, uint2 pixel, float4 value)
{
    if (s.roughness >= kWideMinRoughness)
    {
        return 1.0;
    }
    float share = saturate(4.0 * (value.a / max(luminance(value.rgb), 1e-6) - p.smoothNoise));
    return share > 0.0 && signalMarked(p.frame, p.marks, pixel, kSignalMirrored) ? share : 0.0;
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

float3 guidePosition(FrameConstants* frame, FilterGuide g, uint2 pixel)
{
    float2 center = float2(pixel) + 0.5;
    return cameraRayOrigin(frame, center) + cameraRay(frame, center) * g.distance;
}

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
    FilterGuide center = unpackFilterGuide(gStorageTexturesUint[p.guide][pixel].xy);
    int step = int(p.step);
    AtrousSignal d = atrousBegin(center, p.source.diffuse, center.diffuseRadius, pixel, step, false);
    d.active = d.active && center.valid;
    AtrousSignal s = {};
    AtrousSignal e = {};
    if (!kWide || center.roughness >= kMirrorRoughness)
    {
        s = atrousBegin(center, p.source.specular, center.specularRadius, pixel, step, true);
        if (kWide)
        {
            s.support = wideShare(p, center, pixel, s.center);
            s.active = s.support > 0.0;
        }
        s.active = s.active && center.valid;
    }
    if (!kWide)
    {
        e = atrousBegin(center, p.source.direct, float(step), pixel, step, false);
        e.active = center.valid;
    }
    // The direction of the direct light takes the weights of the light.
    bool directed = !kWide && center.valid && (frame.flags & kFrameLightingGrid) != 0;
    float4 direction = float4(0.0);
    if (kWide ? d.active || s.active : center.valid)
    {
        float3 position = guidePosition(frame, center, pixel);
        float invPlaneLimit = 1.0 / (kDnPlaneThreshold * footprintDistance(frame, position));
        for (int i = 0; i < 8; ++i)
        {
            int2 qi = int2(pixel) + kTapOffsets[i] * step;
            if (any(qi < 0) || any(qi >= int2(frame.extent)))
            {
                continue;
            }
            uint2 q = uint2(qi);
            FilterGuide t = unpackFilterGuide(gStorageTexturesUint[p.guide][q].xy);
            float plane = abs(dot(center.normal, guidePosition(frame, t, q) - position));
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
                float weight = atrousTap(e, gStorageTextures[p.source.direct][q], w, center.normal, t.normal,
                                         center.roughness, false, true);
                if (directed)
                {
                    direction += gStorageTextures[p.source.direction][q] * weight;
                }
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
        if (directed)
        {
            gStorageTextures[p.target.direction][pixel] =
                (direction + e.kept * gStorageTextures[p.source.direction][pixel]) / e.weights;
        }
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
// perspective and the froxel fog. TAAU smooths what noise is left. `age`: the pixel's dn_dynamic texel.
static const float kUnbounded = 3.4e38; // Of a radiance in f32.

void composePixel(DenoiseComposeParams p, uint2 pixel, float3 diffuse, float3 specular, float3 direct, float age,
                  float maxRadiance, bool lit = true)
{
    float3 radiance = remodulate(p.signals, pixel, diffuse, specular, direct, p.frame.exposure);
    float distance = gStorageTextures[p.gbuffer.position][pixel].w;
    radiance = composeDenoised(p.frame, pixel, distance, radiance);
    if ((p.frame.flags & kFrameLightShafts) != 0)
    {
        float2 center = float2(pixel) + 0.5;
        // The upscaler averages the noise of long steps, but drops its history where direct light moves.
        bool averaged = any(p.frame.jitter != 0.0) && unpackAges(age).x == 0;
        radiance += lightShafts(p.frame, p.shafts, cameraRayOrigin(p.frame, center), cameraRay(p.frame, center),
                                distance > 0.0 ? distance : kSkyDistance, averaged ? 2.0 * kShaftStep : kShaftStep,
                                shaftOffset(p.frame, pixel));
    }
    // For TAAU: 0 where `motion` may be that of a mirror's image (dn_temporal), kUnlitSample where the light is that
    // of another surface.
    bool image = any(p.frame.jitter != 0.0) &&
                 showsImage(p.signals.diffuseAlbedo, p.signals.specularAlbedo, pixel,
                            gStorageTextures[p.gbuffer.normal][pixel].w);
    gStorageTextures[p.radiance][pixel] = float4(min(radiance, maxRadiance), image ? 0.0 : lit ? 1.0 : kUnlitSample);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void dnComposeMain(uint3 id : SV_DispatchThreadID)
{
    DenoiseComposeParams p = gCompose;
    if (any(id.xy >= p.frame.extent))
    {
        return;
    }
    float3 direct = gStorageTextures[p.filtered.direct][id.xy].rgb;
    if (p.blockLights != nullptr)
    {
        direct += p.frame.exposure * gatherBlockLight(p.frame, p.gbuffer, p.blockLights, id.xy);
    }
    composePixel(p, id.xy, gStorageTextures[p.filtered.diffuse][id.xy].rgb,
                 gStorageTextures[p.filtered.specular][id.xy].rgb, direct,
                 gStorageTextures[p.dynamic][id.xy].x, kUnbounded);
}

// What a lit pixel of another surface or orientation counts beside one of the same, so that a pixel
// none of whose lit neighbours fits takes the light of the nearest.
static const float kStrangerWeight = 1e-4;
// The bounds of how much brighter or darker than the lit pixels around it its own normal makes a pixel.
static const float2 kRelightRange = float2(0.1, 3.0);
// Mean cosine of the light from which on that counts, and counts fully: where light grazes, the rounding of
// the normals decides, and much of it is a highlight that does not follow the cosine.
static const float2 kRelightCosine = float2(0.05, 0.25);
// What the filtered reflection of a mirror counts for beside the pixel's own samples, in samples; of a rougher one more.
static const float kReflectionPrior = 1.5;
// The same for the light of other pixels where the surface turns: of lit pixels that do not fit, and per weight that does.
static const float kStrangerPrior = 0.25;
static const float kFittingPrior = 16.0;
static const float kFewFit = 0.02; // Sum of weights up to which a pixel looks farther.

// dn_compose with a lighting grid (docs/rendering.md §6.4): every pixel takes the light of the four lit
// pixels around it that share its plane and orientation.
[shader("compute")]
[numthreads(8, 8, 1)]
void dnComposeSparseMain(uint3 id : SV_DispatchThreadID)
{
    DenoiseComposeParams p = gCompose;
    FrameConstants* frame = p.frame;
    FrameConstants* lighting = p.lighting;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    float4 position = gStorageTextures[p.gbuffer.position][id.xy];
    uint2 own = id.xy / p.divisor;
    if (position.w <= 0.0)
    {
        composePixel(p, id.xy, float3(0.0), float3(0.0), float3(0.0), 0.0, p.maxRadiance);
        return;
    }
    float4 normal = gStorageTextures[p.gbuffer.normal][id.xy];
    // The lit pixel q lies at q + 0.5 + jitter of the lighting grid.
    float2 at = (float2(id.xy) + 0.5 + frame.jitter) / float(p.divisor) - 0.5 - lighting.jitter;
    int2 base = int2(floor(at));
    float2 f = at - float2(base);
    int2 last = int2(lighting.extent) - 1;
    float invPlaneLimit = 1.0 / (kDnPlaneThreshold * footprintDistance(frame, position.xyz));
    float3 diffuse = float3(0.0);
    float3 specular = float3(0.0);
    float3 direct = float3(0.0);
    float4 direction = float4(0.0);
    float weights = 0.0;
    float fitting = 0.0;
    float specularWeights = 0.0;
    float best = -1.0;
    uint2 nearest = own;
    // The four around it, then the next five on the pixel's side if none of the four fits.
    int2 side = select(f < 0.5, int2(-1), int2(2));
    int2 outer[5] = { int2(side.x, 0), int2(side.x, 1), int2(0, side.y), int2(1, side.y), side };
    for (int i = 0; i < 9; ++i)
    {
        if (i == 4 && weights > kFewFit)
        {
            break;
        }
        int2 corner = i < 4 ? int2(i & 1, i >> 1) : outer[i - 4];
        uint2 q = uint2(clamp(base + corner, int2(0), last));
        FilterGuide g = unpackFilterGuide(gStorageTexturesUint[p.guide][q].xy);
        if (!g.valid)
        {
            continue;
        }
        float2 b = max(1.0 - abs(float2(corner) - f), float2(0.0));
        float tent = i < 4 ? b.x * b.y + 1e-3 : 0.1;
        float plane = exp(-abs(dot(normal.xyz, guidePosition(lighting, g, q) - position.xyz)) * invPlaneLimit);
        float stranger = i < 4 ? kStrangerWeight : 0.0;
        float fit = tent * plane * normalWeight(normal.xyz, g.normal, normal.w, false);
        float w = fit + tent * stranger;
        fitting += fit;
        float ws = tent * (plane * normalWeight(normal.xyz, g.normal, normal.w, true) *
                               saturate(1.0 - 4.0 * abs(g.roughness - normal.w)) + stranger);
        diffuse += gStorageTextures[p.filtered.diffuse][q].rgb * w;
        direct += gStorageTextures[p.filtered.direct][q].rgb * w;
        direction += gStorageTextures[p.filtered.direction][q] * w;
        specular += gStorageTextures[p.filtered.specular][q].rgb * ws;
        weights += w;
        specularWeights += ws;
        if (ws > best)
        {
            best = ws;
            nearest = q;
        }
    }
    if (weights > 0.0)
    {
        diffuse /= weights;
        direct /= weights;
        // The lit pixels had normals of their own. As light adds up, what the sum of theirs brings any other one
        // is exact as long as all of it comes from the front.
        if (direction.w > 0.0)
        {
            float relit = clamp(dot(normal.xyz, direction.xyz) / direction.w, kRelightRange.x, kRelightRange.y);
            float cosine = direction.w / max(length(direction.xyz), 1e-12);
            direct *= lerp(1.0, relit, smoothstep(kRelightCosine.x, kRelightCosine.y, cosine));
        }
        specular /= specularWeights;
        if (showsImage(p.signals.diffuseAlbedo, p.signals.specularAlbedo, id.xy, normal.w))
        {
            // The mirror's image moves as dn_temporal found it to.
            gStorageTextures[p.motion][id.xy] = gStorageTextures[p.litMotion][nearest] * float(p.divisor);
        }
    }
    uint instance = gStorageTexturesUint[p.gbuffer.visibility][id.xy].x;
    float3 diffuseAlbedo = gStorageTextures[p.signals.diffuseAlbedo][id.xy].rgb;
    float3 specularAlbedo = gStorageTextures[p.signals.specularAlbedo][id.xy].rgb;
    uint kind = sampledKind(frame.extent, p.gbuffer.normal, p.gbuffer.visibility, id.xy, normal);
    if (kind == kSampledReflection)
    {
        float smooth = 1.0 - normal.w / kSampledRoughness;
        float prior = kReflectionPrior / (smooth * smooth);
        bool metal = samplesDirect(diffuseAlbedo, specularAlbedo);
        specular = withSamples(frame, p.samples, id.xy, instance, metal ? specular + direct : specular, prior).rgb;
        diffuse += metal ? direct : float3(0.0);
        direct = metal ? float3(0.0) : direct;
    }
    else if (kind == kSampledLight)
    {
        float3 borrowed = (diffuse * diffuseAlbedo + specular * specularAlbedo) / (diffuseAlbedo + specularAlbedo) + direct;
        float4 light = withSamples(frame, p.samples, id.xy, instance, borrowed, kStrangerPrior + kFittingPrior * fitting, 0.25);
        fitting = light.w >= 1.0 ? 1.0 : fitting;
        diffuse = float3(0.0);
        specular = float3(0.0);
        direct = light.rgb;
    }
    composePixel(p, id.xy, diffuse, specular, direct, gStorageTextures[p.dynamic][own].x, p.maxRadiance,
                 fitting > kFewFit);
}
