// SPDX-License-Identifier: Apache-2.0
// Denoiser front half (docs/rendering.md §6.2): dn_temporal with the prepass fused in (firefly
// clamp, hit distance, non-finite guard), slow/fast histories, antilag, luminance moments, and the
// reprojection of dn_stabilize's history. Both signals, diffuse and specular, are processed in one dispatch.
// Values are the exposed demodulated signals of §6.1.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/denoise.slang";
import "common/geometry.slang";
import "common/random.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<DenoiseTemporalParams> gTemporal;

static const float kFireflySigmas = 3.0;
static const float kDiffuseMaxLength = 32.0;
static const float kFastMaxLength = 3.0;
static const float kAntilagSigmas = 2.0;
// A non-finite input is replaced by 0 and restarts the pixel's history.
struct PreparedSignal
{
    float4 value;   // firefly-clamped rgb, clamped hit distance
    bool restart;   // the input was non-finite
    float2 moments; // 3×3 spatial luminance moments, for pixels whose history is still short
};

// The §6.2 prepass, fused into dn_temporal: one 3×3 read of the raw signal gives both the firefly
// limit (center luminance clamped to mean + 3σ of its finite 8 neighbors) and the spatial moments.
PreparedSignal prepareSignal(uint texture, int2 pixel, int2 extent)
{
    PreparedSignal o;
    float4 center = gStorageTextures[texture][uint2(pixel)];
    o.restart = !all(isfinite(center.rgb));
    float3 x = o.restart ? float3(0.0) : center.rgb;
    float sum = 0.0;
    float sum2 = 0.0;
    float count = 0.0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 q = pixel + int2(dx, dy);
            if ((dx == 0 && dy == 0) || any(q < 0) || any(q >= extent))
            {
                continue;
            }
            float l = luminance(gStorageTextures[texture][uint2(q)].rgb);
            if (!isfinite(l))
            {
                continue;
            }
            sum += l;
            sum2 += l * l;
            count += 1.0;
        }
    }
    float l = luminance(x);
    if (count > 0.0 && l > 0.0)
    {
        float mean = sum / count;
        float limit = mean + kFireflySigmas * sqrt(max(sum2 / count - mean * mean, 0.0));
        x = l > limit ? x * (limit / l) : x;
        l = min(l, limit);
    }
    o.value = float4(x, o.restart ? kMaxHitDistance : clampHitDistance(center.a));
    o.moments = float2(sum + l, sum2 + l * l) / (count + 1.0);
    return o;
}

// Variances are stored as standard deviations: an exposed luminance above ~256 squares past the
// f16 maximum (65504), and signals reach kMaxSignal. The moments keep the deviation rather than
// sqrt(m2), so the variance is not recovered by cancelling two rounded values.
struct TemporalOut
{
    float4 slow;     // rgb, history length
    float2 fast;     // luminance, hit distance
    float2 moments;  // m1, sqrt(m2 - m1²)
    float4 filtered; // rgb, standard deviation
};

// `fastIn` is the previous fast history's (luminance, hit distance) for this signal, `momentsIn`
// its (m1, m2). A non-finite input restarts the history: length 0, so the next sample replaces it.
// `lengthScale` < 1 cuts the history length after an internal-extent change (§7.3).
TemporalOut temporalSignal(PreparedSignal input, uint slowIn, float2 fastIn, float2 momentsIn, DnTaps taps,
                           float maxLength, float lengthScale, inout Random random)
{
    float hd = input.value.a;
    float3 x = input.value.rgb;
    float l = luminance(x);
    float length = 0.0;
    float3 slow = x;
    float fast = l;
    float2 moments = float2(l, l * l);
    if (taps.count > 0 && !input.restart)
    {
        float4 s = fetchTaps(slowIn, taps);
        length = s.a * lengthScale;
        slow = s.rgb;
        fast = fastIn.x;
        moments = momentsIn;
    }
    float newLength = min(length + 1.0, maxLength);
    float a = 1.0 / newLength;
    slow = lerp(slow, x, a);
    fast = lerp(fast, l, 1.0 / min(length + 1.0, kFastMaxLength));
    float previousVariance = max(moments.y - moments.x * moments.x, 0.0);
    moments = lerp(moments, float2(l, l * l), a);
    // Per-sample variance: temporal moments, or the 3×3 spatial estimate while the history is short.
    float2 m = newLength < kFastMaxLength ? input.moments : moments;
    float sampleVariance = max(m.y - m.x * m.x, 0.0);

    // Antilag: a slow history more than 2σ away from the fast one is pulled back and shortened,
    // with σ the deviation of the fast history's mean of up to kFastMaxLength samples. After a
    // lighting step the temporal moments mix both levels and their variance grows with the step
    // itself, which would widen the window enough to hide the lag. The per-sample variance is
    // therefore the least of the updated moments, the moments before this sample (the old level's
    // noise, which detects a brightening) and the current 3×3 spatial variance (the new level's
    // noise, which detects a darkening).
    float spatialVariance = max(input.moments.y - input.moments.x * input.moments.x, 0.0);
    float variance = min(min(sampleVariance, previousVariance), spatialVariance);
    float sigma = sqrt(variance / min(length + 1.0, kFastMaxLength));
    float ls = luminance(slow);
    if (abs(ls - fast) > kAntilagSigmas * sigma)
    {
        // Rescaled onto the fast history itself: a slow history left at the band edge would carry
        // a 2σ bias that the restarted 1/n average sheds only harmonically.
        slow = ls > 0.0 ? slow * (fast / ls) : x;
        newLength = min(newLength, kFastMaxLength);
    }
    // f16 storage: stochastic rounding keeps the long exponential average unbiased.
    slow = float3(stochasticHalf(slow.r, random.next()), stochasticHalf(slow.g, random.next()),
                  stochasticHalf(slow.b, random.next()));
    TemporalOut o;
    o.slow = float4(slow, input.restart ? 0.0 : newLength);
    o.fast = float2(fast, hd);
    o.moments = float2(moments.x, sqrt(max(moments.y - moments.x * moments.x, 0.0)));
    // The slow history averages newLength samples: the filter's edge-stopping uses the variance of
    // that mean.
    o.filtered = float4(slow, sqrt(sampleVariance / newLength));
    return o;
}

float4 reprojectStable(uint stableIn, DnTaps taps, bool restart)
{
    return taps.count > 0 && !restart ? float4(fetchTaps(stableIn, taps).rgb, 1.0) : float4(0.0);
}

// Both signals' (m1, m2) from the stored (m1, deviation), rebuilt per tap so the bilinear blend
// averages m2 itself.
float4 fetchMoments(uint texture, DnTaps t)
{
    float4 sum = float4(0.0);
    for (uint i = 0; i < 4; ++i)
    {
        if (t.weight[i] > 0.0)
        {
            float4 m = gStorageTextures[texture][t.pixel[i]];
            sum += float4(m.x, m.y * m.y + m.x * m.x, m.z, m.w * m.w + m.z * m.z) * t.weight[i];
        }
    }
    return sum;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void dnTemporalMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gTemporal.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    DenoiseTemporalParams p = gTemporal;
    gStorageTexturesUint[p.guideOut][id.xy] = uint4(gStorageTexturesUint[p.visibility][id.xy].x, 0, 0, 0);
    DnSurface current = currentSurface(p.gbuffer, p.visibility, id.xy);
    if (!current.valid)
    {
        gStorageTextures[p.slowOut.diffuse][id.xy] = float4(0.0);
        gStorageTextures[p.slowOut.specular][id.xy] = float4(0.0);
        gStorageTextures[p.fastOut][id.xy] = float4(0.0, kMaxHitDistance, 0.0, kMaxHitDistance);
        gStorageTextures[p.momentsOut][id.xy] = float4(0.0);
        gStorageTextures[p.filtered.diffuse][id.xy] = float4(0.0);
        gStorageTextures[p.filtered.specular][id.xy] = float4(0.0);
        gStorageTextures[p.stableOut.diffuse][id.xy] = float4(0.0);
        gStorageTextures[p.stableOut.specular][id.xy] = float4(0.0);
        return;
    }
    int2 extent = int2(frame.extent);
    PreparedSignal diffuseInput = prepareSignal(p.input.diffuse, int2(id.xy), extent);
    PreparedSignal specularInput = prepareSignal(p.input.specular, int2(id.xy), extent);
    DnTaps diffuseTaps;
    DnTaps specularTaps;
    diffuseTaps.count = 0;
    specularTaps.count = 0;
    float4 momentsIn = float4(0.0);
    float4 fastIn = float4(0.0);
    if (p.reset == 0)
    {
        // The histories live on the unjittered pixel grid (§7.1): pixel p holds the mean over the
        // jitter sequence of its samples, so a still camera reads them texel-exact. Following
        // each frame's jitter instead resamples them bilinearly every frame, which blurred
        // edges over several pixels under TAAU.
        float2 unjitter = frame.jitter * float2(frame.prevInternalExtent) / float2(frame.extent) - frame.prevJitter;
        float2 surfacePixel = previousPixel(frame, id.xy, gStorageTextures[p.motion][id.xy].xy) - unjitter;
        float3 specularPixel = specularPrevPixel(frame, p.surfaces, surfacePixel, unjitter, p.fastIn, current,
                                                 specularInput.value.a);
        // Rough or rejected virtual motion falls back to the surface motion: reuse its taps.
        bool shared = all(specularPixel.xy == surfacePixel);
        diffuseTaps = historyTaps(frame, p.surfaces, p.guide, current, surfacePixel);
        specularTaps = shared ? diffuseTaps : historyTaps(frame, p.surfaces, p.guide, current, specularPixel.xy);
        specularTaps.count = specularPixel.z > 0.0 ? specularTaps.count : 0;
        momentsIn = fetchMoments(p.momentsIn, diffuseTaps);
        fastIn = fetchTaps(p.fastIn, diffuseTaps);
        if (!shared)
        {
            momentsIn.zw = fetchMoments(p.momentsIn, specularTaps).zw;
            fastIn.zw = fetchTaps(p.fastIn, specularTaps).zw;
        }
    }
    // dn_stabilize's history, reprojected here so the taps are tested once.
    gStorageTextures[p.stableOut.diffuse][id.xy] =
        reprojectStable(p.stableIn.diffuse, diffuseTaps, diffuseInput.restart);
    gStorageTextures[p.stableOut.specular][id.xy] =
        reprojectStable(p.stableIn.specular, specularTaps, specularInput.restart);
    Random random = Random(id.xy, frame.frameIndex, 11);
    float specularMaxLength = lerp(6.0, kDiffuseMaxLength, smoothstep(0.05, 0.5, current.roughness));
    // A dynamic-resolution step changes every pixel's footprint: half the history survives it.
    float lengthScale = all(frame.extent == frame.prevInternalExtent) ? 1.0 : 0.5;
    TemporalOut d = temporalSignal(diffuseInput, p.slowIn.diffuse, fastIn.xy, momentsIn.xy, diffuseTaps,
                                   kDiffuseMaxLength, lengthScale, random);
    TemporalOut s = temporalSignal(specularInput, p.slowIn.specular, fastIn.zw, momentsIn.zw, specularTaps,
                                   specularMaxLength, lengthScale, random);
    gStorageTextures[p.slowOut.diffuse][id.xy] = d.slow;
    gStorageTextures[p.slowOut.specular][id.xy] = s.slow;
    gStorageTextures[p.fastOut][id.xy] = float4(d.fast, s.fast);
    gStorageTextures[p.momentsOut][id.xy] = float4(d.moments, s.moments);
    gStorageTextures[p.filtered.diffuse][id.xy] = d.filtered;
    gStorageTextures[p.filtered.specular][id.xy] = s.filtered;
}
