// SPDX-License-Identifier: Apache-2.0
// Denoiser front half (docs/rendering.md §6.2): dn_temporal with the prepass fused in (firefly
// clamp, hit distance, non-finite guard), slow/fast histories, antilag, luminance moments, and the
// reprojection of dn_stabilize's history. Both signals, diffuse and specular, are processed in one dispatch.
// Values are the exposed demodulated signals of §6.1.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/denoise.slang";
import "common/geometry.slang";
import "common/random.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<DenoiseTemporalParams> gTemporal;

static const float kFireflySigmas = 6.0;
static const float kFireflyHistoryScale = 16.0;
static const float kDiffuseMaxLength = 32.0;
// ReSTIR temporal reuse correlates consecutive frames (GI confidence cap 30), so a long history holds
// far fewer independent samples than its length: the filter variance divides by at most this.
static const float kVarianceMaxLength = 12.0;
static const float kFastMaxLength = 3.0;
static const float kAntilagSigmas = 3.0;
static const float kSpatialStepRelMin = 0.15;
static const float kSpatialStepMaxCv2 = 0.1;
// A non-finite input is replaced by 0 and restarts the pixel's history.
struct PreparedSignal
{
    float4 value;   // finite rgb, clamped hit distance
    bool restart;   // the input was non-finite
    float2 moments; // First and second luminance moments of the neighbors, excluding the center
    float2 trimmed; // The same without the brightest neighbor, for the firefly limit
    float centerWeight;
};

// Gather spatial evidence from up to eight neighbors. Set the firefly limit after reprojection.
PreparedSignal prepareSignal(uint texture, int2 pixel, int2 extent)
{
    PreparedSignal o;
    float4 center = gStorageTextures[texture][uint2(pixel)];
    o.restart = !all(isfinite(center));
    float3 x = o.restart ? float3(0.0) : center.rgb;
    float sum = 0.0;
    float sum2 = 0.0;
    float count = 0.0;
    float brightest = -1.0;
    float2 others = float2(0.0); // Moments of every neighbor but the brightest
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
            if (brightest >= 0.0)
            {
                float lower = min(l, brightest);
                others += float2(lower, lower * lower);
            }
            brightest = max(brightest, l);
        }
    }
    o.value = float4(x, o.restart ? kMaxHitDistance : clampHitDistance(center.a));
    o.moments = float2(sum, sum2) / max(count, 1.0);
    // Spatial reuse can hand one firefly sample to adjacent pixels: through the brightest neighbor's
    // moments, a firefly pair would raise its own limit past both values and enter the history.
    o.trimmed = count > 1.0 ? others / (count - 1.0) : o.moments;
    o.centerWeight = rcp(count + 1.0);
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
                           float maxLength, float lengthScale, float3 stable, bool sparse, bool smoothHd,
                           bool clampFireflies, float exposureRatio, inout Random random)
{
    float hd = input.value.a;
    float3 x = input.value.rgb;
    float l = luminance(x);
    float4 history = float4(0.0);
    if (taps.count > 0 && !input.restart)
    {
        history = fetchTaps(slowIn, taps);
        history.rgb *= exposureRatio;
    }
    float length = history.a * lengthScale;
    // Heavy-tailed diffuse (indirect bounces, SSS) and sparse specular returns can be the only
    // bright sample in a 3×3 block. Once history exists, floor the firefly clamp by temporal
    // moments and the stabilized mean so legitimate tail samples are not clipped to dark neighbors.
    float mean = input.moments.x;
    float spatialVariance = max(input.moments.y - mean * mean, 0.0);
    float previousVariance = max(momentsIn.y - momentsIn.x * momentsIn.x, 0.0);
    // One neighbor may raise the limit at most kFireflyHistoryScale times above the others' level.
    float trimmedLevel = input.trimmed.x + sqrt(max(input.trimmed.y - input.trimmed.x * input.trimmed.x, 0.0));
    float limit = min(mean + kFireflySigmas * sqrt(spatialVariance), kFireflyHistoryScale * trimmedLevel);
    if (length > 0.0)
    {
        limit = max(limit, kFireflyHistoryScale * (max(momentsIn.x, luminance(stable)) + sqrt(previousVariance)));
    }
    if (clampFireflies && l > limit)
    {
        x *= limit / l;
        l = limit;
    }
    // History fix: use the reprojected, spatially reconstructed estimate as a prior until
    // the raw average has enough samples. Never seed a disocclusion from invalid taps.
    // Retain a weak recurrent blur after warmup; strong feedback would erase highlights.
    float fix = sparse ? lerp(0.7, 0.025, saturate(length / 6.0)) : 0.0;
    float3 slow = lerp(history.rgb, stable, fix);
    float fast = fastIn.x;
    float2 moments = momentsIn;
    float newLength = min(length + 1.0, maxLength);
    float a = 1.0 / newLength;
    // One diffuse GI ray that hits the adjacent wall of a crease would shrink the filter radius
    // below the second À-Trous step for that frame: average finite hit distances over the history.
    if (smoothHd && length > 0.0 && fastIn.y < kMaxHitDistance && hd < kMaxHitDistance)
    {
        hd = lerp(fastIn.y, hd, a);
    }
    slow = lerp(slow, x, a);
    fast = lerp(fast, l, 1.0 / min(length + 1.0, kFastMaxLength));
    float2 sampleMoments = float2(l, l * l);
    moments = lerp(moments, sampleMoments, a);
    float2 spatial = lerp(input.moments, sampleMoments, input.centerWeight);
    float2 m = newLength < kFastMaxLength ? spatial : moments;
    float sampleVariance = max(m.y - m.x * m.x, 0.0);
    spatialVariance = max(spatial.y - spatial.x * spatial.x, 0.0);

    // Fast EMA alpha=1/3 has variance v/5 for IID inputs. Taking the minimum of temporal and 3×3
    // spatial variance is biased low on heavy-tailed signals and resets history preferentially on
    // downward noise excursions: use both temporal estimates and require spatial sign agreement.
    // On non-sparse signals, a moving shadow leaves temporal variance inflated after the step;
    // detect a clean step when the 3×3 neighborhood agrees tightly (low spatial CV) and |slow - fast|
    // exceeds both 3 spatial standard errors and a 15% relative change.
    float ls = luminance(slow);
    float threshold = kAntilagSigmas * sqrt(max(previousVariance, sampleVariance) / 5.0 + spatialVariance / 9.0);
    float spatialThreshold = max(kAntilagSigmas * sqrt(spatialVariance / 5.0), kSpatialStepRelMin * max(ls, fast));
    bool spatialStep = !sparse && abs(ls - fast) > spatialThreshold &&
                       spatialVariance < kSpatialStepMaxCv2 * spatial.x * spatial.x;
    if ((abs(ls - fast) > threshold || spatialStep) && (fast - ls) * (spatial.x - ls) > 0.0)
    {
        slow = ls > 0.0 ? min(slow * (fast / ls), float3(kMaxSignal)) : x;
        newLength = min(newLength, kFastMaxLength);
    }
    // f16 storage: stochastic rounding keeps the long exponential average unbiased.
    slow = float3(stochasticHalf(slow.r, random.next()), stochasticHalf(slow.g, random.next()),
                  stochasticHalf(slow.b, random.next()));
    TemporalOut o;
    o.slow = float4(slow, input.restart ? 0.0 : newLength);
    o.fast = float2(fast, hd);
    o.moments = float2(moments.x, sqrt(max(moments.y - moments.x * moments.x, 0.0)));
    // Approximate standard error; recurrent feedback and reservoir reuse correlate samples.
    o.filtered = float4(slow, sqrt(sampleVariance / min(newLength, kVarianceMaxLength)));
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
    float specularMaxLength = 1.0;
    bool glossy = current.roughness >= kMirrorRoughness && current.roughness < kDnGlossyLimit;
    if (p.reset == 0)
    {
        // The histories live on the unjittered pixel grid (§7.1): pixel p holds the mean over the
        // jitter sequence of its samples, so a still camera reads them texel-exact. Following
        // each frame's jitter instead resamples them bilinearly every frame, which blurred
        // edges over several pixels under TAAU.
        float2 unjitter = frame.jitter * float2(frame.prevInternalExtent) / float2(frame.extent) - frame.prevJitter;
        float2 surfacePixel = previousPixel(frame, id.xy, gStorageTextures[p.motion][id.xy].xy) - unjitter;
        diffuseTaps = historyTaps(frame, p.surfaces, p.guide, current, surfacePixel);
        momentsIn = fetchMoments(p.momentsIn, diffuseTaps);
        fastIn = fetchTaps(p.fastIn, diffuseTaps);
        if (glossy && diffuseTaps.count > 0 && !specularInput.restart)
        {
            float depth = length(current.position);
            float f = lerp(reflectionFraction(fastIn.w, depth), reflectionFraction(specularInput.value.a, depth), 0.25);
            specularInput.value.a = clampHitDistance(depth * f / max(1.0 - f, 1e-6));
        }
        float2 specularPixel = specularPrevPixel(frame, p.surfaces, surfacePixel, unjitter, p.fastIn, current,
                                                 specularInput.value.a, specularMaxLength);
        bool shared = all(specularPixel == surfacePixel);
        specularTaps = shared ? diffuseTaps : historyTaps(frame, p.surfaces, p.guide, current, specularPixel);
        if (!shared)
        {
            momentsIn.zw = fetchMoments(p.momentsIn, specularTaps).zw;
            fastIn.zw = fetchTaps(p.fastIn, specularTaps).zw;
        }
    }
    // The histories hold the previous frame's pre-exposure: rescale luminances, and m2 by its square.
    float r = frame.exposureRatio;
    momentsIn *= float4(r, r * r, r, r * r);
    fastIn *= float4(r, 1.0, r, 1.0);
    // dn_stabilize's history, reprojected here so the taps are tested once.
    float4 diffuseStable = reprojectStable(p.stableIn.diffuse, diffuseTaps, diffuseInput.restart) * float4(r, r, r, 1.0);
    gStorageTextures[p.stableOut.diffuse][id.xy] = diffuseStable;
    float4 specularStable = reprojectStable(p.stableIn.specular, specularTaps, specularInput.restart) * float4(r, r, r, 1.0);
    gStorageTextures[p.stableOut.specular][id.xy] = specularStable;
    Random random = Random(id.xy, frame.frameIndex, 11);
    // A dynamic-resolution step changes every pixel's footprint: half the history survives it.
    float lengthScale = all(frame.extent == frame.prevInternalExtent) ? 1.0 : 0.5;
    // Thin-wall transport samples opposite hemispheres stochastically. Its diffuse
    // returns can be as sparse as glossy ones; keep ordinary diffuse shadows responsive.
    uint material = frame.instances[current.instance].material;
    bool thin = false;
    if ((frame.materials[material].flags & kMaterialExtension) != 0)
    {
        thin = frame.materialExtensions[material].diffuseTransmission > 0.0;
    }
    TemporalOut d = temporalSignal(diffuseInput, p.slowIn.diffuse, fastIn.xy, momentsIn.xy, diffuseTaps,
                                   kDiffuseMaxLength, lengthScale, diffuseStable.rgb, thin, true, true, r, random);
    TemporalOut s = temporalSignal(specularInput, p.slowIn.specular, fastIn.zw, momentsIn.zw, specularTaps,
                                   specularMaxLength, lengthScale, specularStable.rgb, glossy, false,
                                   current.roughness >= kMirrorRoughness, r, random);
    gStorageTextures[p.slowOut.diffuse][id.xy] = d.slow;
    gStorageTextures[p.slowOut.specular][id.xy] = s.slow;
    gStorageTextures[p.fastOut][id.xy] = float4(d.fast, s.fast);
    gStorageTextures[p.momentsOut][id.xy] = float4(d.moments, s.moments);
    gStorageTextures[p.filtered.diffuse][id.xy] = d.filtered;
    gStorageTextures[p.filtered.specular][id.xy] = s.filtered;
}
