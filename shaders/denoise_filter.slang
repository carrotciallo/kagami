// SPDX-License-Identifier: Apache-2.0
// Denoiser back half (docs/rendering.md §6.2): dn_atrous (3×3 edge-aware À-Trous iteration with a
// per-pixel radius limit) and dn_stabilize (output-side temporal blend with YCoCg clamping, fused
// with remodulation: signals times their demodulation factors, plus emission and aerial
// perspective).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/atmosphere.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/denoise.slang";
import "common/restir_di.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<DenoiseAtrousParams> gAtrous;
[[vk::push_constant]] ConstantBuffer<DenoiseStabilizeParams> gStabilize;

static const float kLuminanceSigma = 4.0;
static const float kDiffuseNormalPower = 64.0;
static const float kStabilizeAlpha = 0.2;
static const float kCenterWeight = 0.25; // B3 3×3 kernel center
// Steps 8 and 16 widen diffuse only: they would smear glossy reflections of small emitters.
static const int kSpecularMaxStep = 4;

// Per-pixel radius limit in pixels (§6.2): the hit distance projected at the view depth for
// diffuse; for specular, the lobe's footprint hd · tan(half-angle) at the virtual depth. The GGX
// lobe half-angle is taken as atan(α).
float filterRadius(DnSurface s, float hd, bool specular)
{
    float depth = length(s.position);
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
};

AtrousSignal atrousBegin(DnSurface center, uint source, float hd, uint2 pixel, int step, bool specular)
{
    AtrousSignal a;
    a.center = gStorageTextures[source][pixel];
    a.sum = a.center.rgb * kCenterWeight;
    a.variance = a.center.a * a.center.a * kCenterWeight * kCenterWeight;
    a.weights = kCenterWeight;
    // §6.1 bypass: mirrors skip spatial filtering.
    float radius = max(filterRadius(center, hd, specular), 1.0);
    a.support = specular ? saturate(2.0 * radius / float(step) - 1.0) : 1.0;
    a.active = specular ? center.roughness >= kMirrorRoughness && a.support > 0.0 && step <= kSpecularMaxStep
                        : float(step) <= radius;
    return a;
}

void atrousTap(inout AtrousSignal a, float4 tap, float w, float3 centerNormal, float3 tapNormal,
               float roughness, bool specular)
{
    float normal = normalWeight(centerNormal, tapNormal, roughness, specular);
    float l = luminance(tap.rgb);
    float lc = luminance(a.center.rgb);
    // A center-only range test lets a dark pixel pull down a noisy neighbor but
    // rejects that neighbor in return. Bound the extra diffuse range by the center
    // luminance: a high-variance penumbra must not wash out the umbra.
    float tapScale = kLuminanceSigma * tap.a;
    float scale = max(kLuminanceSigma * a.center.a + 1e-4, specular ? tapScale : min(tapScale, 0.25 * lc));
    float wl = w * normal * a.support * exp(-abs(l - lc) / scale);
    a.sum += tap.rgb * wl;
    a.variance += tap.a * tap.a * wl * wl;
    a.weights += wl;
}

float4 atrousEnd(AtrousSignal a)
{
    if (!a.active)
    {
        return a.center;
    }
    return float4(a.sum / a.weights, sqrt(a.variance) / a.weights);
}

// The 3×3 kernel tap offsets of iteration `step` and their B3-spline weights (center excluded).
static const int2 kTapOffsets[8] = { int2(-1, -1), int2(0, -1), int2(1, -1), int2(-1, 0),
                                     int2(1, 0),   int2(-1, 1), int2(0, 1),  int2(1, 1) };
static const float kTapWeights[8] = { 0.0625, 0.125, 0.0625, 0.125, 0.125, 0.0625, 0.125, 0.0625 };

// 5-tap cross kernel for larger steps (step >= 2): centre 1/4, arms 3/16; halves random texture fetches.
static const int2 kCrossOffsets[4] = { int2(0, -1), int2(-1, 0), int2(1, 0), int2(0, 1) };

// Keep taps in registers only until consumed, without a per-pixel array.
void atrousPair(DenoiseAtrousParams p, DnSurface center, uint2 pixel)
{
    FrameConstants* frame = p.frame;
    int step = int(p.step);
    float4 fast = gStorageTextures[p.fast][pixel];
    AtrousSignal d = atrousBegin(center, p.source.diffuse, fast.y, pixel, step, false);
    AtrousSignal s = atrousBegin(center, p.source.specular, fast.w, pixel, step, true);
    if (!d.active && !s.active)
    {
        gStorageTextures[p.target.diffuse][pixel] = d.center;
        gStorageTextures[p.target.specular][pixel] = s.center;
        return;
    }

    float depth = length(center.position);
    float invPlaneLimit = 1.0 / (kDnPlaneThreshold * depth);
    if (step >= 2 && step < 8) // larger steps use 3×3: a cross kernel leaves a visible grid
    {
        [unroll]
        for (int i = 0; i < 4; ++i)
        {
            int2 qi = int2(pixel) + kCrossOffsets[i] * step;
            if (any(qi < 0) || any(qi >= int2(frame.extent)))
            {
                continue;
            }
            uint2 q = uint2(qi);
            DnSurface t = currentGeometry(p.gbuffer, q);
            float4 dt = d.active ? gStorageTextures[p.source.diffuse][q] : float4(0.0);
            float4 st = s.active ? gStorageTextures[p.source.specular][q] : float4(0.0);
            float plane = abs(dot(center.normal, t.position - center.position));
            float w = t.valid ? 0.1875 * exp(-plane * invPlaneLimit) : 0.0;
            if (d.active && w > 0.0)
            {
                atrousTap(d, dt, w, center.normal, t.normal, center.roughness, false);
            }
            if (s.active && w > 0.0)
            {
                atrousTap(s, st, w, center.normal, t.normal, center.roughness, true);
            }
        }
    }
    else
    {
        [unroll]
        for (int i = 0; i < 8; ++i)
        {
            int2 qi = int2(pixel) + kTapOffsets[i] * step;
            if (any(qi < 0) || any(qi >= int2(frame.extent)))
            {
                continue;
            }
            uint2 q = uint2(qi);
            DnSurface t = currentGeometry(p.gbuffer, q);
            float4 dt = d.active ? gStorageTextures[p.source.diffuse][q] : float4(0.0);
            float4 st = s.active ? gStorageTextures[p.source.specular][q] : float4(0.0);
            float plane = abs(dot(center.normal, t.position - center.position));
            float w = t.valid ? kTapWeights[i] * exp(-plane * invPlaneLimit) : 0.0;
            if (d.active && w > 0.0)
            {
                atrousTap(d, dt, w, center.normal, t.normal, center.roughness, false);
            }
            if (s.active && w > 0.0)
            {
                atrousTap(s, st, w, center.normal, t.normal, center.roughness, true);
            }
        }
    }
    gStorageTextures[p.target.diffuse][pixel] = atrousEnd(d);
    gStorageTextures[p.target.specular][pixel] = atrousEnd(s);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void dnAtrousMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gAtrous.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    DenoiseAtrousParams p = gAtrous;
    DnSurface center = currentGeometry(p.gbuffer, id.xy);
    if (!center.valid)
    {
        gStorageTextures[p.target.diffuse][id.xy] = gStorageTextures[p.source.diffuse][id.xy];
        gStorageTextures[p.target.specular][id.xy] = gStorageTextures[p.source.specular][id.xy];
        return;
    }
    atrousPair(p, center, id.xy);
}

float3 toYCoCg(float3 c)
{
    return float3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * c.r - 0.5 * c.b, -0.25 * c.r + 0.5 * c.g - 0.25 * c.b);
}

float3 fromYCoCg(float3 c)
{
    return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z);
}

// Blends the reprojected stable history (w = 0 without history), clamped to the 3×3 YCoCg box of
// the filtered signal, toward the current value with α = 0.2. The output's w keeps the hit
// distance for the next frame's virtual reprojection.
float4 stabilizeSignal(uint filtered, float4 history, float hd, uint2 pixel)
{
    float3 current = gStorageTextures[filtered][pixel].rgb;
    if (history.w == 0.0)
    {
        return float4(current, hd);
    }
    float3 lo = toYCoCg(current);
    float3 hi = lo;
    int2 extent = int2(gStabilize.frame.extent);
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            if (dx == 0 && dy == 0)
            {
                continue;
            }
            int2 q = clamp(int2(pixel) + int2(dx, dy), int2(0), extent - 1);
            float3 y = toYCoCg(gStorageTextures[filtered][uint2(q)].rgb);
            lo = min(lo, y);
            hi = max(hi, y);
        }
    }
    float3 clamped = fromYCoCg(clamp(toYCoCg(history.rgb), lo, hi));
    return float4(max(lerp(clamped, current, kStabilizeAlpha), float3(0.0)), hd);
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

// Reuse the stabilization bindings: filtered holds the packed color and linear depth.
[shader("compute")]
[numthreads(8, 8, 1)]
void rrPackMain(uint3 id : SV_DispatchThreadID)
{
    DenoiseStabilizeParams p = gStabilize;
    if (any(id.xy >= p.frame.extent))
    {
        return;
    }
    float3 diffuse = gStorageTextures[p.signals.diffuse][id.xy].rgb;
    float3 specular = gStorageTextures[p.signals.specular][id.xy].rgb;
    float3 color = remodulate(p.signals, id.xy, diffuse, specular, 1.0);
    float4 position = gStorageTextures[p.gbuffer.position][id.xy];
    float depth = position.w > 0.0 ? mul(p.frame.viewProjection, float4(position.xyz, 1.0)).w : 1e5;
    gStorageTextures[p.filtered.diffuse][id.xy] = float4(color, 1.0);
    gStorageTextures[p.filtered.specular][id.xy] = float4(depth, 0.0, 0.0, 0.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void rrComposeMain(uint3 id : SV_DispatchThreadID)
{
    DenoiseStabilizeParams p = gStabilize;
    if (any(id.xy >= p.frame.extent))
    {
        return;
    }
    float distance = gStorageTextures[p.gbuffer.position][id.xy].w;
    if (distance > 0.0)
    {
        float3 color = gStorageTextures[p.filtered.diffuse][id.xy].rgb / p.frame.exposure;
        gStorageTextures[p.radiance][id.xy] =
            float4(composeDenoised(p.frame, id.xy, distance, color), 1.0);
    }
}

// dn_stabilize, then remodulation: the stabilized signals times their demodulation factors, plus
// emission, aerial perspective and the froxel fog.
[shader("compute")]
[numthreads(8, 8, 1)]
void dnStabilizeMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gStabilize.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    DenoiseStabilizeParams p = gStabilize;
    float4 fast = gStorageTextures[p.fast][id.xy];
    float4 diffuse =
        stabilizeSignal(p.filtered.diffuse, gStorageTextures[p.stable.diffuse][id.xy], fast.y, id.xy);
    float4 specular =
        stabilizeSignal(p.filtered.specular, gStorageTextures[p.stable.specular][id.xy], fast.w, id.xy);
    gStorageTextures[p.stable.diffuse][id.xy] = diffuse;
    gStorageTextures[p.stable.specular][id.xy] = specular;
    float3 radiance = remodulate(p.signals, id.xy, diffuse.rgb, specular.rgb, frame.exposure);
    float distance = gStorageTextures[p.gbuffer.position][id.xy].w;
    radiance = composeDenoised(frame, id.xy, distance, radiance);
    gStorageTextures[p.radiance][id.xy] = float4(radiance, 1.0);
}
