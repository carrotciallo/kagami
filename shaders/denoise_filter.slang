// SPDX-License-Identifier: Apache-2.0
// Denoiser back half (docs/rendering.md §6.2): dn_atrous (3×3 edge-aware À-Trous iteration with a
// per-pixel radius limit) and dn_stabilize (output-side temporal blend with YCoCg clamping, fused
// with remodulation: signals times their demodulation factors, plus emission and aerial
// perspective).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/atmosphere.slang";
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
    float c = saturate(dot(n, m));
    if (!specular)
    {
        return pow(c, kDiffuseNormalPower);
    }
    // Roughness-lobe overlap: a lobe of width α tolerates normals within about α of each other.
    float alpha = roughness * roughness;
    return pow(c, clamp(2.0 / max(alpha * alpha, 1e-6), kDiffuseNormalPower, 4096.0));
}

// One signal's À-Trous state: whether it filters this iteration, its center value and the
// luminance edge-stopping scale from the kernel-weighted variance estimate.
struct AtrousSignal
{
    bool active;
    float4 center;
    float luminanceScale;
    float3 sum;
    float variance;
    float weights;
};

AtrousSignal atrousBegin(DnSurface center, uint source, float hd, uint2 pixel, int step, bool specular)
{
    AtrousSignal a;
    a.center = gStorageTextures[source][pixel];
    a.sum = a.center.rgb * kCenterWeight;
    a.variance = a.center.a * kCenterWeight * kCenterWeight;
    a.weights = kCenterWeight;
    a.luminanceScale = 1.0;
    // §6.1 bypass: mirrors skip spatial filtering.
    a.active = !(specular && center.roughness < kMirrorRoughness) &&
               float(step) <= max(filterRadius(center, hd, specular), 1.0);
    return a;
}

void atrousTap(inout AtrousSignal a, float4 tap, float w, float normal)
{
    float l = luminance(tap.rgb);
    float lc = luminance(a.center.rgb);
    float wl = w * normal * exp(-abs(l - lc) / a.luminanceScale);
    a.sum += tap.rgb * wl;
    a.variance += tap.a * wl * wl;
    a.weights += wl;
}

float4 atrousEnd(AtrousSignal a)
{
    if (!a.active)
    {
        return a.center;
    }
    return float4(a.sum / a.weights, a.variance / (a.weights * a.weights));
}

// The 3×3 kernel tap offsets of iteration `step` and their B3-spline weights (center excluded).
static const int2 kTapOffsets[8] = { int2(-1, -1), int2(0, -1), int2(1, -1), int2(-1, 0),
                                     int2(1, 0),   int2(-1, 1), int2(0, 1),  int2(1, 1) };
static const float kTapWeights[8] = { 0.0625, 0.125, 0.0625, 0.125, 0.125, 0.0625, 0.125, 0.0625 };

// Both signals share the neighbor geometry loads: one 3×3 pass reads each tap's G-buffer once.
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
    // Pass 1: neighbor values and the kernel-weighted variance estimate of each signal.
    float4 dTaps[8];
    float4 sTaps[8];
    bool inside[8];
    float2 varianceEstimate = float2(d.center.a, s.center.a) * kCenterWeight;
    float kernelSum = kCenterWeight;
    for (int i = 0; i < 8; ++i)
    {
        int2 q = int2(pixel) + kTapOffsets[i] * step;
        inside[i] = all(q >= 0) && all(q < int2(frame.extent));
        if (!inside[i])
        {
            continue;
        }
        dTaps[i] = gStorageTextures[p.source.diffuse][uint2(q)];
        sTaps[i] = gStorageTextures[p.source.specular][uint2(q)];
        varianceEstimate += float2(dTaps[i].a, sTaps[i].a) * kTapWeights[i];
        kernelSum += kTapWeights[i];
    }
    varianceEstimate /= kernelSum;
    d.luminanceScale = kLuminanceSigma * sqrt(max(varianceEstimate.x, 0.0)) + 1e-4;
    s.luminanceScale = kLuminanceSigma * sqrt(max(varianceEstimate.y, 0.0)) + 1e-4;
    // Pass 2: geometry edge-stopping, shared by both signals.
    float depth = length(center.position);
    for (int i = 0; i < 8; ++i)
    {
        if (!inside[i])
        {
            continue;
        }
        uint2 q = uint2(int2(pixel) + kTapOffsets[i] * step);
        DnSurface t = currentGeometry(p.gbuffer, q);
        if (!t.valid)
        {
            continue;
        }
        float plane = abs(dot(center.normal, t.position - center.position));
        float w = kTapWeights[i] * exp(-plane / (kDnPlaneThreshold * depth));
        if (d.active)
        {
            atrousTap(d, dTaps[i], w, normalWeight(center.normal, t.normal, center.roughness, false));
        }
        if (s.active)
        {
            atrousTap(s, sTaps[i], w, normalWeight(center.normal, t.normal, center.roughness, true));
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
    float3 lo = float3(1e30);
    float3 hi = float3(-1e30);
    int2 extent = int2(gStabilize.frame.extent);
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 q = clamp(int2(pixel) + int2(dx, dy), int2(0), extent - 1);
            float3 y = toYCoCg(gStorageTextures[filtered][uint2(q)].rgb);
            lo = min(lo, y);
            hi = max(hi, y);
        }
    }
    float3 clamped = fromYCoCg(clamp(toYCoCg(history.rgb), lo, hi));
    return float4(max(lerp(clamped, current, kStabilizeAlpha), float3(0.0)), hd);
}

// dn_stabilize, then remodulation: the stabilized signals times their demodulation factors, plus
// emission and aerial perspective.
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
    if (distance > 0.0 && (frame.flags & kFrameAtmosphere) != 0)
    {
        float2 uv = (float2(id.xy) + 0.5) / float2(frame.extent);
        radiance = applyAerialPerspective(frame.sky, uv, distance, radiance);
    }
    gStorageTextures[p.radiance][id.xy] = float4(radiance, 1.0);
}
