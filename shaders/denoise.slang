// SPDX-License-Identifier: Apache-2.0
// Denoiser front half (docs/rendering.md §6.2): dn_temporal with the prepass fused in (hit
// distance, non-finite guard), slow/fast histories, antilag, luminance moments, and the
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
[[vk::push_constant]] ConstantBuffer<DenoiseDynamicParams> gDynamic;

static const float kDiffuseMaxLength = 32.0;
// ReSTIR temporal reuse correlates consecutive frames (GI confidence cap 30), so a long history holds
// far fewer independent samples than its length: the filter variance divides by at most this.
static const float kVarianceMaxLength = 12.0;
// A history shorter than this takes its variance from the 3×3 neighborhood, and antilag shortens
// a history down to it, never further.
static const float kFixLength = 3.0;
static const float kFastLength = 6.0;
static const float kAntilagSigmas = 2.0;
// Relative excursion × history length at which antilag halves the way to kFixLength.
static const float kAntilagSensitivity = 12.0;
static const float kOutlierCap = 3.0;
// Frames a pixel stays dynamic after its last ray that met a moving instance.
static const float kDynamicFrames = 8.0;
// A non-finite input is replaced by 0 and restarts the pixel's history.
struct PreparedSignal
{
    float4 value;   // finite rgb, clamped hit distance
    bool restart;   // the input was non-finite
    float2 moments; // First and second luminance moments of the neighbors, excluding the center
    float centerWeight;
    float brightest; // Largest neighbor luminance
};

// Gather spatial evidence from up to eight neighbors on the center's instance (`visibility`
// texture): a 1-2 px fence wire otherwise took the floor behind it as its antilag reference, and
// the clamp pulled the wire's history to the floor's brightness (#216).
PreparedSignal prepareSignal(uint texture, uint visibility, int2 pixel, int2 extent)
{
    PreparedSignal o;
    float4 center = gStorageTextures[texture][uint2(pixel)];
    o.restart = !all(isfinite(center));
    float3 x = o.restart ? float3(0.0) : center.rgb;
    float sum = 0.0;
    float sum2 = 0.0;
    float count = 0.0;
    o.brightest = 0.0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 q = pixel + int2(dx, dy);
            if ((dx == 0 && dy == 0) || any(q < 0) || any(q >= extent) ||
                gStorageTexturesUint[visibility][uint2(q)].x != gStorageTexturesUint[visibility][uint2(pixel)].x)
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
            o.brightest = max(o.brightest, l);
            count += 1.0;
        }
    }
    o.value = float4(x, o.restart ? kMaxHitDistance : clampHitDistance(center.a));
    o.moments = float2(sum, sum2) / max(count, 1.0);
    o.centerWeight = rcp(count + 1.0);
    return o;
}

// Pre-accumulation blur of the diffuse signal (§6.2): four rotated tangent-plane taps on the same
// surface, radius 5 px for a new history down to 2.5 px after 16 frames, limited by the hit
// distance. Less variance enters the history, so a pixel next to a crease no longer converges low
// on its own few samples (#184). The raw moments and brightest neighbor stay unblurred for
// antilag. A restarted (non-finite) center is 0 and stays unblurred. Blurring specular too cost
// 0.07 SDR RMSE on the clearcoat and glass views.
// With a history, a tap also needs a history mean near the center's, within the noise of such a
// mean plus 2 %: a sun shadow edge separates two noise-free means and keeps its sharpness, while
// noisy GI stays inside the tolerance (#216: blurring across them washed out hard shadows in the
// alpha cutout gate and lifted glass umbrae). Comparing means, not raw samples, keeps
// heavy-tailed taps from being rejected one-sidedly. `history` is the center's reprojected history
// luminance and `moments` its raw-sample moments, both in this frame's exposure; history 0: none.
void preBlur(DenoiseTemporalParams p, DnSurface surface, uint2 pixel, float age, float history, float2 moments,
             inout PreparedSignal d)
{
    if (d.restart || surface.roughness < kMirrorRoughness)
    {
        return;
    }
    FrameConstants* frame = p.frame;
    float depth = length(surface.position);
    float scale = projectedPixels(frame, 1.0, depth);
    float radius = min(lerp(5.0, 2.5, saturate(age / 16.0)), max(1.5, scale * d.value.a));
    float3 sum = d.value.rgb;
    float weight = 1.0;
    // Two history means differ by noise of the order of the deviation over the root of the
    // independent samples behind them (kVarianceMaxLength). A new history compares raw samples
    // instead, within the 3x3 neighbors' deviation: its one frame soon carries little weight.
    float samples = clamp(age, 1.0, kVarianceMaxLength);
    float center = luminance(d.value.rgb);
    float tolerance = history > 0.0
                          ? sqrt(max(moments.y - moments.x * moments.x, 0.0) / samples) + 0.02 * history + 1e-6
                          : sqrt(max(d.moments.y - d.moments.x * d.moments.x, 0.0)) + 0.1 * d.moments.x + 1e-6;
    // A per-pixel, per-frame rotation turns the fixed pattern into noise the history averages out.
    Random random = Random(pixel, frame.frameIndex, 37);
    float angle = random.next() * 6.2831853;
    float2 direction = float2(cos(angle), sin(angle));
    // Taps lie in the tangent plane, so a grazing surface is not blurred along its depth.
    float3 n = surface.normal;
    float3 tangent = normalize(cross(abs(n.z) < 0.9 ? float3(0, 0, 1) : float3(0, 1, 0), n));
    float3 bitangent = cross(n, tangent);
    for (int i = 0; i < 4; ++i)
    {
        float2 offset = direction * (radius * sqrt((float(i) + 0.5) * 0.25));
        // Golden-angle step (137.5°).
        direction = -0.73736888 * direction + 0.67549029 * float2(-direction.y, direction.x);
        float3 point = surface.position + (tangent * offset.x + bitangent * offset.y) / scale;
        float4 clip = mul(frame.viewProjection, float4(point, 1.0));
        if (clip.w <= 0.0)
        {
            continue;
        }
        // viewProjection includes the jitter: pixel p's surface projects to p + 0.5.
        int2 q = int2(floor((clip.xy / clip.w * 0.5 + 0.5) * float2(frame.extent)));
        if (any(q < 0) || any(q >= int2(frame.extent)) || all(q == int2(pixel)))
        {
            continue;
        }
        DnSurface t = currentGeometry(p.gbuffer, uint2(q));
        float3 x = gStorageTextures[p.input.diffuse][uint2(q)].rgb;
        if (!t.valid || !all(isfinite(x)))
        {
            continue;
        }
        float plane = abs(dot(n, t.position - surface.position));
        float w = exp(-plane / (0.002 * depth)) * pow(saturate(dot(n, t.normal)), 64.0);
        if (history <= 0.0)
        {
            w *= exp(-abs(luminance(x) - center) / tolerance);
        }
        else
        {
            float2 previous = previousUnjitteredPixel(frame, uint2(q), gStorageTextures[p.motion][uint2(q)].xy);
            int2 h = int2(floor(previous));
            if (all(h >= 0) && all(h < int2(frame.prevInternalExtent)))
            {
                float4 tap = gStorageTextures[p.slowIn.diffuse][uint2(h)];
                if (tap.a > 0.0)
                {
                    w *= exp(-abs(luminance(tap.rgb) * frame.exposureRatio - history) / tolerance);
                }
            }
        }
        sum += w * x;
        weight += w;
    }
    d.value.rgb = sum / weight;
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
// `dynamic`: the pixel's lighting changes through a moving instance (§6.2), so antilag follows its
// 3×3 neighborhood at once instead of averaging through the slower, unbiased box.
TemporalOut temporalSignal(PreparedSignal input, uint slowIn, float2 fastIn, float2 momentsIn, DnTaps taps,
                           float maxLength, float lengthScale, float3 stable, bool sparse, bool smoothHd,
                           bool dynamic, float exposureRatio, inout Random random)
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
    // No firefly clamp: gi_trace's boiling filter removes the persistent outliers at the source
    // (§5.2). Clamping here darkened every view by up to 1.7 SDR levels and, through a floor that
    // rose with the history it fed, still let those outliers in (§6.2).
    float previousVariance = max(momentsIn.y - momentsIn.x * momentsIn.x, 0.0);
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
    float2 sampleMoments = float2(l, l * l);
    moments = lerp(moments, sampleMoments, a);
    float2 spatial = lerp(input.moments, sampleMoments, input.centerWeight);
    float2 m = newLength < kFixLength ? spatial : moments;
    float sampleVariance = max(m.y - m.x * m.x, 0.0);
    float spatialVariance = max(spatial.y - spatial.x * spatial.x, 0.0);
    // The antilag reference is the 3×3 mean averaged over kFastLength frames, not one raw sample:
    // a raw sample of a heavy-tailed signal sits below the mean most frames.
    // The brightest of the 3×3 pixels is capped at kOutlierCap times the mean of the others: one
    // outlier otherwise lifted the reference of all its neighbors and the clamp pulled their
    // histories up into a cross. Dropping it outright biased the reference low.
    float n = 1.0 / input.centerWeight;
    float b = max(input.brightest, l);
    float others = max(spatial.x * n - b, 0.0) / max(n - 1.0, 1.0);
    // A pixel with no neighbor on its surface is its own reference.
    float reference = n > 1.0 ? (others * (n - 1.0) + min(b, kOutlierCap * others)) / n : l;
    fast = lerp(fast, reference, 1.0 / min(length + 1.0, dynamic ? kFixLength : kFastLength));

    // Antilag: clamp the history's luminance symmetrically into a box around the reference and
    // shorten, never reset, its length by the relative excursion. A one-sided trigger that rescaled
    // the history to the reference fired more often below the mean and lost up to 2.4 % of the
    // energy on mirror0 (§6.2). A young history is barely clamped.
    float ls = luminance(slow);
    // The temporal variance stays inflated for a while after a moving shadow passes: dynamic pixels
    // take the spatial term alone. Elsewhere it holds the correlated ReSTIR swings, which a
    // spatial box alone mistook for steps on walls (§6.2).
    float box = kAntilagSigmas *
                sqrt((dynamic ? 0.0 : max(previousVariance, sampleVariance) / kFastLength) + spatialVariance / 9.0);
    float clamped = clamp(ls, fast - box, fast + box);
    float target = lerp(clamped, ls, 1.0 / (1.0 + 2.0 * length));
    if (target != ls)
    {
        slow = ls > 0.0 ? min(slow * (target / ls), float3(kMaxSignal)) : x;
        float excursion = abs(ls - clamped) / max(ls, clamped);
        newLength = dynamic ? min(newLength, kFixLength)
                            : lerp(min(newLength, kFixLength), newLength,
                                   1.0 / (1.0 + excursion * length / kAntilagSensitivity));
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
    gStorageTexturesUint[p.guideOut][id.xy] = uint4(gStorageTexturesUint[p.gbuffer.visibility][id.xy].x, 0, 0, 0);
    DnSurface current = currentSurface(p.gbuffer, p.gbuffer.visibility, id.xy);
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
    PreparedSignal diffuseInput = prepareSignal(p.input.diffuse, p.gbuffer.visibility, int2(id.xy), extent);
    PreparedSignal specularInput = prepareSignal(p.input.specular, p.gbuffer.visibility, int2(id.xy), extent);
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
    float4 diffuseHistory = diffuseTaps.count > 0 ? fetchTaps(p.slowIn.diffuse, diffuseTaps) : float4(0.0);
    // The histories hold the previous frame's pre-exposure: rescale luminances, and m2 by its square.
    float r = frame.exposureRatio;
    momentsIn *= float4(r, r * r, r, r * r);
    fastIn *= float4(r, 1.0, r, 1.0);
    float guide = diffuseHistory.a > 0.0 ? luminance(diffuseHistory.rgb) * r : 0.0;
    preBlur(p, current, id.xy, diffuseHistory.a, guide, momentsIn.xy, diffuseInput);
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
    bool dynamic = gStorageTextures[p.dynamic][id.xy].x > 0.0;
    TemporalOut d = temporalSignal(diffuseInput, p.slowIn.diffuse, fastIn.xy, momentsIn.xy, diffuseTaps,
                                   kDiffuseMaxLength, lengthScale, diffuseStable.rgb, thin, true, dynamic, r, random);
    TemporalOut s = temporalSignal(specularInput, p.slowIn.specular, fastIn.zw, momentsIn.zw, specularTaps,
                                   specularMaxLength, lengthScale, specularStable.rgb, glossy, false, dynamic, r,
                                   random);
    gStorageTextures[p.slowOut.diffuse][id.xy] = d.slow;
    gStorageTextures[p.slowOut.specular][id.xy] = s.slow;
    gStorageTextures[p.fastOut][id.xy] = float4(d.fast, s.fast);
    gStorageTextures[p.momentsOut][id.xy] = float4(d.moments, s.moments);
    gStorageTextures[p.filtered.diffuse][id.xy] = d.filtered;
    gStorageTextures[p.filtered.specular][id.xy] = s.filtered;
}

// dn_dynamic (§6.2): the dynamic-lighting age, 1 where a ray of this frame met a moving instance
// in the 3×3 neighborhood (GI rays find it sparsely), otherwise the previous age at the
// reprojected pixel minus 1 / kDynamicFrames.
[shader("compute")]
[numthreads(8, 8, 1)]
void dnDynamicMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gDynamic.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    DenoiseDynamicParams p = gDynamic;
    int2 extent = int2(frame.extent);
    float marked = 0.0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 q = int2(id.xy) + int2(dx, dy);
            if (all(q >= 0) && all(q < extent))
            {
                marked = max(marked, gStorageTextures[p.emission][uint2(q)].a);
            }
        }
    }
    float age = 0.0;
    int2 previous = int2(floor(previousUnjitteredPixel(frame, id.xy, gStorageTextures[p.motion][id.xy].xy)));
    if (p.reset == 0 && all(previous >= 0) && all(previous < int2(frame.prevInternalExtent)))
    {
        age = gStorageTextures[p.ageIn][uint2(previous)].x - 1.0 / kDynamicFrames;
    }
    gStorageTextures[p.ageOut][id.xy] = float4(marked > 0.0 ? 1.0 : max(age, 0.0), 0.0, 0.0, 0.0);
}
