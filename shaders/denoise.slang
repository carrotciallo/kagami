// SPDX-License-Identifier: Apache-2.0
// Denoiser front half (docs/rendering.md §6.2): dn_temporal with the prepass fused in (hit
// distance, non-finite guard), slow/fast histories, antilag and luminance moments. The diffuse,
// specular and direct signals are processed in one dispatch.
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
// Diffuse light keeps this many frames where it does not change: 32 left slow patches in evenly lit rooms.
// Where it does, dn_temporal measures how fast (steadyLength) and keeps the history short enough to lag
// behind by no more than kDiffuseLag of the light, however many rays meet something that moves.
static const float kIndirectMaxLength = 128.0;
static const float kDiffuseLag = 0.02;
static const float kChangeFrames = 12.0; // Memory of a tile.
static const float kChangeSigmas = 2.5; // A smaller difference counts as noise, which would cut the history again and again.
// Longest history of specular light but in mirrors, where a moving instance changes the lighting
// (dn_dynamic). Shortening is enough: rays that meet the instance mark much of a room, and clamping
// such pixels to their 3x3 neighborhood cost a floor before a mirror a tenth of all its light.
static const float kDynamicSpecularLength = 6.0;
// The same for direct light, which carries little noise: a third frame, and the widening of
// a new history, blurred the edge of a moving shadow over 3 px more.
static const float kDynamicDirectLength = 2.0;
// Where unblocked light from a moving emitter is all that changes.
static const float kMovingEmitterLength = 3.0;
// A history shorter than this takes its variance from the 3×3 neighborhood, and antilag shortens
// a history down to it, never further.
static const float kFixLength = 3.0;
// Below the first length antilag leaves a history alone, from the second on it clamps fully. The
// reference of a heavy-tailed signal sits below its mean while few samples back it: clamping a
// new history to it cost mirror0 11 % of its energy at frame 2.
static const float kAntilagYoung = 2.0;
static const float kAntilagMature = 12.0;
// Range-weight widening of a new history for dn_atrous, down to 1 at kDiffuseMaxLength, or for the
// specular signal at kSpecularSettled, as its history stays short under parallax: until samples add
// up, the filter is all that hides their noise.
static const float kYoungWiden = 4.0;
static const float kSpecularSettled = 12.0;
static const float kFastLength = 6.0;
static const float kAntilagSigmas = 2.0;
// Relative excursion × history length at which antilag halves the way to kFixLength.
static const float kAntilagSensitivity = 12.0;
static const float kOutlierCap = 3.0;
// Marks in the 3x3 pixels that make direct light dynamic. Where a dim emitter moves, few of the samples pick
// it: with one mark enough, the glowing rim of a turning mirror kept the light of a still lamp grainy.
static const uint kDirectMarks = 3;
// The marks of kSignalBrightened that do so, of the pixels drawn from a disk around it.
static const uint kBrightenedMarks = 2;
static const uint kBrightenedTaps = 24;
static const float kBrightenedRadius = 10.0; // Pixels.
// By how much the histories of those pixels outshine their samples where a lamp has gone out, and the samples
// the histories where one has come on.
static const float kDimmed = 1.5;
static const float kLit = 2.0;
// Or, where they are quiet, a difference of this share that is so many times its standard error.
static const float kSwitchedShare = 0.1;
static const float kSwitchedSigmas = 4.0;
// How much the noise of lamps counts against the raw signal at the edge of a shadow of a directional light.
static const float kLampNoise = 16.0;
// A non-finite input is replaced by 0 and restarts the pixel's history.
struct PreparedSignal
{
    float4 value;   // finite rgb, clamped hit distance
    bool restart;   // the input was non-finite
    float2 moments; // First and second luminance moments of the neighbors, excluding the center
    float centerWeight;
    float brightest; // Largest neighbor luminance
    float fraction;  // Mean over the 3x3 pixels of hd / (hd + depth)
};

// The 3x3 pixels around `pixel` on its instance, a bit each, row by row; not the center.
uint instanceNeighbors(uint visibility, int2 pixel, int2 extent)
{
    uint instance = gStorageTexturesUint[visibility][uint2(pixel)].x;
    uint mask = 0;
    for (int i = 0; i < 9; ++i)
    {
        int2 q = pixel + int2(i % 3, i / 3) - 1;
        if (i != 4 && all(q >= 0) && all(q < extent) && gStorageTexturesUint[visibility][uint2(q)].x == instance)
        {
            mask |= 1u << i;
        }
    }
    return mask;
}

// Gather spatial evidence from the `neighbors` (instanceNeighbors) on the center's instance: a 1-2 px fence wire otherwise took the floor behind it as its antilag reference, and
// the clamp pulled the wire's history to the floor's brightness (#216). In a mirror (`image`) they also show
// the same image: the side of a turning pane reflected a bright wall, and the clamp drew it as lines on the front.
PreparedSignal prepareSignal(uint texture, uint neighbors, int2 pixel, float depth, bool image)
{
    PreparedSignal o;
    float4 center = gStorageTextures[texture][uint2(pixel)];
    o.restart = !all(isfinite(center));
    float3 x = o.restart ? float3(0.0) : center.rgb;
    float sum = 0.0;
    float sum2 = 0.0;
    float count = 0.0;
    o.brightest = 0.0;
    o.fraction = 0.0;
    for (int i = 0; i < 9; ++i)
    {
        if ((neighbors & (1u << i)) == 0)
        {
            continue;
        }
        float4 tap = gStorageTextures[texture][uint2(pixel + int2(i % 3, i / 3) - 1)];
        float l = luminance(tap.rgb);
        if (!isfinite(l) || (image && !sameImage(clampHitDistance(center.a), clampHitDistance(tap.a))))
        {
            continue;
        }
        o.fraction += reflectionFraction(clampHitDistance(tap.a), depth);
        sum += l;
        sum2 += l * l;
        o.brightest = max(o.brightest, l);
        count += 1.0;
    }
    o.value = float4(x, o.restart ? kMaxHitDistance : clampHitDistance(center.a));
    o.moments = float2(sum, sum2) / max(count, 1.0);
    o.centerWeight = rcp(count + 1.0);
    o.fraction = (o.fraction + reflectionFraction(o.value.a, depth)) * o.centerWeight;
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
    float depth = footprintDistance(frame, surface.position);
    float scale = projectedPixels(frame, 1.0, depth);
    float radius = min(lerp(5.0, 2.5, saturate(age / 16.0)), max(1.5, scale * d.value.a));
    float3 sum = d.value.rgb;
    float weight = 1.0;
    // Two history means differ by noise of the order of the deviation over the root of the
    // samples behind them. A new history compares raw samples instead, within the 3x3 neighbors'
    // deviation: its one frame soon carries little weight.
    float samples = max(age, 1.0);
    float center = luminance(d.value.rgb);
    float tolerance = history > 0.0
                          ? sqrt(max(moments.y - moments.x * moments.x, 0.0) / samples) + 0.02 * history + 1e-6
                          : sqrt(max(d.moments.y - d.moments.x * d.moments.x, 0.0)) + 0.1 * d.moments.x + 1e-6;
    // A per-pixel, per-frame rotation turns the fixed pattern into noise the history averages out.
    Random random = Random(pixel, frame.frameIndex, kRandomDenoisePreBlur);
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
        // Nor a mirror, whose motion this pass may be replacing by that of its image.
        if (!t.valid || t.roughness < kMirrorRoughness || !all(isfinite(x)))
        {
            continue;
        }
        float plane = abs(dot(n, t.position - surface.position));
        float w = exp(-plane / (0.002 * depth)) * pow(saturate(dot(n, t.normal)), 64.0);
        float range = 1.0;
        if (history <= 0.0)
        {
            range = exp(-abs(luminance(x) - center) / tolerance);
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
                    range = exp(-abs(luminance(tap.rgb) * frame.exposureRatio - history) / tolerance);
                }
            }
        }
        // The range-rejected share stays with the center, as in dn_atrous: normalizing it away
        // would lose part of every bright outlier.
        sum += w * lerp(d.value.rgb, x, range);
        weight += w;
    }
    d.value.rgb = sum / weight;
}

// The three denoised signals (docs/rendering.md §6.1).
static const int kDiffuse = 0;  // Indirect light; also direct light of subsurface materials
static const int kSpecular = 1; // Reflections; also direct highlights of smooth lobes
static const int kDirect = 2;   // Direct light of rough lobes, nearly noise-free next to the others

// Variances are stored as standard deviations: an exposed luminance above ~256 squares past the
// f16 maximum (65504), and signals reach kMaxSignal. The moments keep the deviation rather than
// sqrt(m2), so the variance is not recovered by cancelling two rounded values.
struct TemporalOut
{
    float4 slow;     // rgb, history length
    float2 fast;     // luminance, hit distance (direct: slow mean)
    float2 moments;  // m1, sqrt(m2 - m1²)
    float4 filtered; // rgb, standard deviation
};

// `fastIn` is this signal's previous (antilag reference luminance, hit distance), for direct light
// (reference's fast mean, slow mean); `momentsIn` its (m1, m2). A non-finite input restarts the history: length 0, so the next sample replaces it.
// `lengthScale` < 1 cuts the history length after an internal-extent change (§7.3), and 0 drops it.
// `dynamic`: the pixel's lighting changes through a moving instance (§6.2), so antilag follows its
// 3×3 neighborhood at once instead of averaging through the slower, unbiased box; never set for
// the diffuse signal, whose maxLength shrinks instead. Direct light follows this frame's
// neighborhood alone: a moving shadow edge stays where its rays put it.
TemporalOut temporalSignal(int signal, PreparedSignal input, uint slowIn, float2 fastIn, float2 momentsIn,
                           DnTaps taps, float maxLength, float lengthScale, bool dynamic, float exposureRatio,
                           inout Random random)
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
    // No firefly clamp: gi_trace caps and filters the outliers at the source (§5.2). Clamping here
    // darkened every view by up to 1.7 SDR levels and, through a floor that rose with the history
    // it fed, still let those outliers in (§6.2).
    float previousVariance = max(momentsIn.y - momentsIn.x * momentsIn.x, 0.0);
    float fast = fastIn.x;
    float2 moments = momentsIn;
    float newLength = min(length + 1.0, maxLength);
    float a = 1.0 / newLength;
    // One diffuse GI ray that hits the adjacent wall of a crease would shrink the filter radius
    // below the second À-Trous step for that frame: average finite hit distances over the history.
    if (signal == kDiffuse && length > 0.0 && fastIn.y < kMaxHitDistance && hd < kMaxHitDistance)
    {
        hd = lerp(fastIn.y, hd, a);
    }
    float3 slow = lerp(history.rgb, x, a);
    float2 sampleMoments = float2(l, l * l);
    moments = lerp(moments, sampleMoments, a);
    float2 spatial = lerp(input.moments, sampleMoments, input.centerWeight);
    float2 m = newLength < kFixLength || (dynamic && signal == kDirect) ? spatial : moments;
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
    float fastLength = !dynamic ? kFastLength : signal == kDirect ? 1.0 : kFixLength;
    fast = lerp(fast, reference, 1.0 / min(length + 1.0, fastLength));

    // Antilag: clamp the history's luminance symmetrically into a box around the reference and
    // shorten, never reset, its length by the relative excursion. A one-sided trigger that rescaled
    // the history to the reference fired more often below the mean and lost up to 2.4 % of the
    // energy on mirror0 (§6.2).
    float ls = luminance(slow);
    // The temporal variance stays inflated for a while after a moving shadow passes: dynamic pixels
    // take the spatial term alone. Elsewhere it holds the correlated ReSTIR swings, which a
    // spatial box alone mistook for steps on walls (§6.2).
    float box = kAntilagSigmas *
                sqrt((dynamic ? 0.0 : max(previousVariance, sampleVariance) / kFastLength) + spatialVariance / 9.0);
    // A static shadow edge separates the reference, a 3×3 mean, from its own pixel for good, and the
    // clamp lifted the outermost pixels of umbrae under TAAU's jitter. Direct light therefore
    // compares the reference's fast mean with its slow one, kept in `hd` (the signal has no hit
    // distance), and moves its history by their difference.
    bool paired = signal == kDirect && !dynamic;
    float slowReference = lerp(fastIn.y, reference, a);
    float compared = paired ? slowReference : ls;
    float clamped = clamp(compared, fast - box, fast + box);
    float corrected = !paired ? clamped
                      : clamped < compared ? ls * (clamped / compared)
                                           : ls + (clamped - compared);
    float spared = !dynamic ? 1.0 - smoothstep(kAntilagYoung, kAntilagMature, length)
                   : signal == kDirect ? 0.0
                                       : 1.0 / (1.0 + 2.0 * length);
    float target = lerp(corrected, ls, spared);
    if (target != ls)
    {
        slow = ls > 0.0 ? min(slow * (target / ls), float3(kMaxSignal)) : x;
        float excursion = abs(compared - clamped) / max(compared, clamped);
        newLength = dynamic ? min(newLength, kFixLength)
                            : lerp(min(newLength, kFixLength), newLength,
                                   1.0 / (1.0 + excursion * length / kAntilagSensitivity));
    }
    if (signal == kDirect)
    {
        hd = dynamic ? fast : lerp(clamped, slowReference, spared);
    }
    // f16 storage: stochastic rounding keeps the long exponential average unbiased.
    slow = float3(stochasticHalf(slow.r, random.next()), stochasticHalf(slow.g, random.next()),
                  stochasticHalf(slow.b, random.next()));
    TemporalOut o;
    o.slow = float4(slow, input.restart ? 0.0 : newLength);
    o.fast = float2(fast, hd);
    o.moments = float2(moments.x, sqrt(max(moments.y - moments.x * moments.x, 0.0)));
    // Approximate standard error: DI reservoir reuse correlates samples.
    float settled = signal == kSpecular ? kSpecularSettled : kDiffuseMaxLength;
    float widen = dynamic && signal == kDirect ? 1.0 : lerp(kYoungWiden, 1.0, saturate(newLength / settled));
    o.filtered = float4(slow, widen * sqrt(sampleVariance / newLength));
    return o;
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

// The direct light of `pixel`, where what outshines the third brightest pixel around a pixel is spread over its
// `neighbors` (instanceNeighbors). A lamp of many whose light mostly does not arrive leaves rare samples that stand
// for all of them, and a history of a few frames shows each as a dot that is gone in the next frame. The pixels
// exchange that light and lose none of it. A lit pixel at the corner of a hard shadow has three lit ones around it.
float3 spreadOutliers(DenoiseTemporalParams p, int2 pixel, uint neighbors)
{
    int2 last = int2(p.frame.extent) - 1;
    float light[25];
    for (uint i = 0; i < 25; ++i)
    {
        int2 q = clamp(pixel + int2(i % 5, i / 5) - 2, int2(0), last);
        light[i] = luminance(gStorageTextures[p.input.direct][uint2(q)].rgb);
    }
    float3 sum = float3(0.0);
    float share = 0.125 * float(countbits(neighbors));
    for (uint i = 0; i < 9; ++i)
    {
        bool center = i == 4;
        if (!center && (neighbors & (1u << i)) == 0)
        {
            continue;
        }
        uint at = (i / 3 + 1) * 5 + i % 3 + 1;
        float3 brightest = float3(0.0); // In descending order.
        for (uint k = 0; k < 9; ++k)
        {
            float l = k == 4 ? 0.0 : light[at + (k / 3) * 5 + k % 3 - 6];
            brightest = l > brightest.x   ? float3(l, brightest.xy)
                        : l > brightest.y ? float3(brightest.x, l, brightest.y)
                                          : float3(brightest.xy, max(brightest.z, l));
        }
        float excess = light[at] > brightest.z ? 1.0 - brightest.z / light[at] : 0.0;
        float3 x = gStorageTextures[p.input.direct][uint2(pixel + int2(i % 3, i / 3) - 1)].rgb;
        sum += center ? x * (1.0 - excess * share) : isfinite(light[at]) ? x * (0.125 * excess) : float3(0.0);
    }
    return sum;
}

// How far, in [0, 1], `pixel` lies at the narrow edge of a shadow of a directional light: a lit and an
// occluded sample within 2 px, and a narrow penumbra (common/signals.slang shadowCode). The history of the
// direct signal there is a blur of the edge, as wide as the jitter and the resampling under motion make it,
// while TAAU puts the raw samples where the jitter had them. Beside the edge the light of directional lights has
// no noise, unless another one has a wide penumbra there. That of lamps has: under the moon it was all grain, of
// which TAAU kept the dark, along every moulding of a front that street lamps light. So the raw signal counts by
// how the directional light compares with that noise, over the pixels and in the history (`variance`).
float shadowEdge(DenoiseTemporalParams p, int2 pixel, uint instance, float variance)
{
    const uint kLights = 0x155; // The lower bit of each code.
    int2 last = int2(p.frame.extent) - 1;
    uint codes[25];
    uint lit = 0;
    uint occluded = 0;
    for (uint i = 0; i < 25; ++i)
    {
        int2 q = clamp(pixel + int2(i % 5, i / 5) - 2, int2(0), last);
        codes[i] = uint(gStorageTextures[p.input.direct][uint2(q)].w);
        lit |= ~(codes[i] | (codes[i] >> 1));
        occluded |= codes[i] | (codes[i] >> 1);
    }
    if ((lit & occluded & kLights) == 0)
    {
        return 0.0; // Nearly everywhere, so that the instances are seldom read.
    }
    lit = 0;
    uint wide = 0;
    uint medium = 0;
    uint narrow = 0;
    float directional = 0.0;
    float3 lamps = float3(0.0); // Sum of the light, of its square, and count.
    for (uint i = 0; i < 25; ++i)
    {
        int2 q = clamp(pixel + int2(i % 5, i / 5) - 2, int2(0), last);
        if (gStorageTexturesUint[p.gbuffer.visibility][uint2(q)].x == instance)
        {
            uint low = codes[i];
            uint high = low >> 1;
            lit |= ~(low | high);
            wide |= low & ~high;
            medium |= high & ~low;
            narrow |= high & low;
            float light = luminance(gStorageTextures[p.input.direct][uint2(q)].rgb);
            float share = directionalShare(p.emission, uint2(q));
            directional = max(directional, light * share);
            light *= 1.0 - share;
            lamps += float3(light, light * light, 1.0);
        }
    }
    lit &= kLights;
    float edge = (lit & wide) != 0 ? 0.0 : (lit & medium) != 0 ? 0.5 : (lit & narrow) != 0 ? 1.0 : 0.0;
    // An edge that comes and goes under the jitter varies by a quarter of its square.
    float square = directional * directional;
    float mean = lamps.x / lamps.z;
    float noise = max(lamps.y / lamps.z - mean * mean, variance - 0.25 * square);
    return edge * square / max(square + kLampNoise * max(noise, 0.0), 1e-12);
}

// Per 8x8 pixels: by how much this frame's diffuse samples differ from the histories that they join (x),
// the light of those histories (y), their length (z) and the second moment of x (w), each averaged over
// kChangeFrames frames. A pixel's sample is far too noisy to tell; the mean over the tiles around it is not.
groupshared float4 gTiles[9];
groupshared float4 gPixels[64];

// The history length up to which the light around `pixel` lags by kDiffuseLag. A history of n frames trails
// light that changes by d per frame by n * d, which is what the tiles measure at their own length.
float steadyLength(uint2 pixel)
{
    // The quadratic B-spline over the pixel's tile and those around it.
    float2 t = (float2(pixel % 8) + 0.5) / 8.0;
    float2 w[3] = { 0.5 * (1.0 - t) * (1.0 - t), 0.75 - (t - 0.5) * (t - 0.5), 0.5 * t * t };
    float4 sum = float4(0.0);
    float noise = 0.0;
    float weight = 0.0;
    for (uint i = 0; i < 9; ++i)
    {
        float4 tile = gTiles[i];
        float share = tile.z > 0.0 ? w[i % 3].x * w[i / 3].y : 0.0;
        sum += tile * share;
        noise += max(tile.w - tile.x * tile.x, 0.0) * share * share;
        weight += share;
    }
    if (weight <= 0.0)
    {
        return kDiffuseMaxLength;
    }
    // The variance of an exponential mean over n frames is that of one frame over 2n - 1.
    float change = max(abs(sum.x) - kChangeSigmas * sqrt(noise / (2.0 * kChangeFrames - 1.0)), 0.0) / weight;
    float light = sum.y / weight;
    return clamp(sum.z / weight * kDiffuseLag * light / max(change, 1e-6), kFixLength, kIndirectMaxLength);
}

float4 loadTile(int2 tile)
{
    DenoiseTemporalParams p = gTemporal;
    int2 tiles = int2((p.frame.prevInternalExtent + 7) / 8);
    if (p.reset != 0 || any(tile < 0) || any(tile >= tiles) ||
        any(p.frame.extent != p.frame.prevInternalExtent))
    {
        return float4(0.0);
    }
    float r = p.frame.exposureRatio;
    return gStorageTextures[p.changeIn][uint2(tile)] * float4(r, r, 1.0, r * r);
}

// The guide of dn_atrous. Its radius limits (§6.2) are the diffuse hit distance projected at the view depth and, for
// the specular signal, the lobe's footprint hd · tan(half-angle) at the virtual depth. The GGX lobe half-angle is
// taken as atan(α).
uint2 filterGuide(FrameConstants* frame, uint2 pixel, DnSurface s, float diffuseHit, float specularHit)
{
    float depth = footprintDistance(frame, s.position);
    float2 center = float2(pixel) + 0.5;
    FilterGuide g;
    g.valid = true;
    g.distance = dot(s.position - cameraRayOrigin(frame, center), cameraRay(frame, center));
    g.normal = s.normal;
    g.roughness = s.roughness;
    g.diffuseRadius = projectedPixels(frame, diffuseHit, depth);
    g.specularRadius = projectedPixels(frame, specularHit * s.roughness * s.roughness, depth + specularHit);
    return packFilterGuide(g);
}

// The pixel's share of its tile: the sample minus the history's light, that light and its length, and 1; 0
// without a history.
float4 temporalPixel(uint3 id)
{
    FrameConstants* frame = gTemporal.frame;
    if (any(id.xy >= frame.extent))
    {
        return float4(0.0);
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
        gStorageTextures[p.slowOut.direct][id.xy] = float4(0.0);
        gStorageTextures[p.directOut][id.xy] = float4(0.0);
        gStorageTextures[p.filtered.direct][id.xy] = float4(0.0);
        gStorageTexturesUint[p.filterGuide][id.xy] = uint4(0);
        return float4(0.0);
    }
    float depth = footprintDistance(frame, current.position);
    uint neighbors = instanceNeighbors(p.gbuffer.visibility, int2(id.xy), int2(frame.extent));
    PreparedSignal diffuseInput = prepareSignal(p.input.diffuse, neighbors, int2(id.xy), depth, false);
    bool image = current.roughness < kMirrorRoughness;
    PreparedSignal specularInput = prepareSignal(p.input.specular, neighbors, int2(id.xy), depth, image);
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
        if (glossy && !specularInput.restart)
        {
            // Spatial 3x3 reflection fraction without surface-motion history smoothing, which drags
            // background hit distances across reflected silhouettes under motion (#308).
            float f = specularInput.fraction;
            specularInput.value.a = clampHitDistance(depth * f / max(1.0 - f, 1e-6));
        }
        float2 specularPixel = specularPrevPixel(frame, p.gbuffer, id.xy, p.surfaces, surfacePixel, unjitter,
                                                 p.fastIn, current, specularInput.value.a,
                                                 gStorageTextures[p.imageMotion][id.xy].xyz, specularMaxLength);
        // Waves move what they reflect without a motion that a history could follow (§9.7).
        float turned = gStorageTextures[p.reactive][id.xy].x;
        if (turned > 0.0)
        {
            specularMaxLength = min(specularMaxLength, max(0.5 / turned, 1.0));
        }
        if (showsImage(p.diffuseAlbedo, p.specularAlbedo, id.xy, current.roughness) && all(specularPixel >= 0.0) && distance(specularPixel, surfacePixel) > 0.01)
        {
            // TAAU and the passes after it follow the image too (§7.2).
            float2 there = specularPixel / float2(frame.prevInternalExtent) * float2(frame.extent);
            gStorageTextures[p.motion][id.xy] = float4(there - (float2(id.xy) + 0.5), 0.0, 0.0);
        }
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
    float4 change = diffuseHistory.a > 0.0 && !diffuseInput.restart
                        ? float4(luminance(diffuseInput.value.rgb) - guide, guide, diffuseHistory.a, 1.0)
                        : float4(0.0);
    preBlur(p, current, id.xy, diffuseHistory.a, guide, momentsIn.xy, diffuseInput);
    Random random = Random(id.xy, frame.frameIndex, kRandomDenoise);
    // A dynamic-resolution step changes every pixel's footprint: half the history survives it.
    float lengthScale = all(frame.extent == frame.prevInternalExtent) ? 1.0 : 0.5;
    uint2 ages = unpackAges(gStorageTextures[p.dynamic][id.xy].x);
    bool dynamicDirect = shadowsMove(ages.x);
    float directLength = dynamicDirect ? kDynamicDirectLength : ages.x > 0 ? kMovingEmitterLength : kDiffuseMaxLength;
    // Length 0 also starts the antilag reference over, which otherwise pulls the new light back to the dark.
    float directScale = ages.x == kUncoveredAge ? 0.0 : lengthScale;
    float indirectScale = ages.y == kUncoveredAge ? 0.0 : lengthScale;
    bool dynamic = any(ages > 0); // What changes the direct light also changes the light it reflects.
    TemporalOut d = temporalSignal(kDiffuse, diffuseInput, p.slowIn.diffuse, fastIn.xy, momentsIn.xy, diffuseTaps,
                                   steadyLength(id.xy), indirectScale, false,
                                   r, random);
    TemporalOut s = temporalSignal(kSpecular, specularInput, p.slowIn.specular, fastIn.zw, momentsIn.zw, specularTaps,
                                   dynamic && !image ? min(specularMaxLength, kDynamicSpecularLength) : specularMaxLength,
                                   indirectScale, dynamic && image, r, random);
    PreparedSignal directInput = prepareSignal(p.input.direct, neighbors, int2(id.xy), depth, false);
    // (reference's fast mean, slow mean, m1, m2) from the stored (fast, slow, m1, deviation).
    float4 directIn = float4(0.0);
    for (uint i = 0; i < 4; ++i)
    {
        if (diffuseTaps.count > 0 && diffuseTaps.weight[i] > 0.0)
        {
            float4 a = gStorageTextures[p.directIn][diffuseTaps.pixel[i]];
            directIn += float4(a.xyz * r, (a.w * a.w + a.z * a.z) * r * r) * diffuseTaps.weight[i];
        }
    }
    if (ages.x > 0 && !directInput.restart)
    {
        directInput.value.rgb = spreadOutliers(p, int2(id.xy), neighbors);
    }
    TemporalOut t = temporalSignal(kDirect, directInput, p.slowIn.direct, directIn.xy, directIn.zw, diffuseTaps,
                                   directLength, directScale, dynamicDirect, r, random);
    // Only with jitter: the upscaler then averages the raw samples.
    if (any(frame.jitter != 0.0) && !directInput.restart)
    {
        t.filtered = lerp(t.filtered, float4(directInput.value.rgb, 0.0),
                          shadowEdge(p, int2(id.xy), current.instance, t.moments.y * t.moments.y));
    }
    gStorageTextures[p.slowOut.direct][id.xy] = t.slow;
    gStorageTextures[p.directOut][id.xy] = float4(t.fast, t.moments);
    gStorageTextures[p.filtered.direct][id.xy] = t.filtered;
    gStorageTextures[p.slowOut.diffuse][id.xy] = d.slow;
    gStorageTextures[p.slowOut.specular][id.xy] = s.slow;
    gStorageTextures[p.fastOut][id.xy] = float4(d.fast, s.fast);
    gStorageTextures[p.momentsOut][id.xy] = float4(d.moments, s.moments);
    gStorageTextures[p.filtered.diffuse][id.xy] = d.filtered;
    gStorageTextures[p.filtered.specular][id.xy] = s.filtered;
    gStorageTexturesUint[p.filterGuide][id.xy] = uint4(filterGuide(frame, id.xy, current, d.fast.y, s.fast.y), 0, 0);
    return change;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void dnTemporalMain(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    DenoiseTemporalParams p = gTemporal;
    if (index < 9)
    {
        uint2 center = min(group.xy * 8 + 4, p.frame.extent - 1);
        int2 moved = int2(round(gStorageTextures[p.motion][center].xy / 8.0));
        gTiles[index] = loadTile(int2(group.xy) + moved + int2(index % 3, index / 3) - 1);
    }
    GroupMemoryBarrierWithGroupSync();
    gPixels[index] = temporalPixel(id);
    GroupMemoryBarrierWithGroupSync();
    if (index == 0)
    {
        float4 sum = float4(0.0);
        for (uint i = 0; i < 64; ++i)
        {
            sum += gPixels[i];
        }
        float3 mean = sum.xyz / max(sum.w, 1.0);
        float4 now = float4(mean, mean.x * mean.x);
        float4 before = gTiles[4];
        gStorageTextures[p.changeOut][group.xy] =
            sum.w == 0.0 ? float4(0.0) : before.z > 0.0 ? lerp(before, now, 1.0 / kChangeFrames) : now;
    }
}

// dn_guide: the instance ids that dn_temporal writes, for frames that a vendor denoises.
[shader("compute")]
[numthreads(8, 8, 1)]
void dnGuideMain(uint3 id : SV_DispatchThreadID)
{
    if (all(id.xy < gTemporal.frame.extent))
    {
        gStorageTexturesUint[gTemporal.guideOut][id.xy] =
            uint4(gStorageTexturesUint[gTemporal.gbuffer.visibility][id.xy].x, 0, 0, 0);
    }
}

// dn_dynamic (§6.2): the ages of dynamic light (common/signals.slang), kDynamicFrames where a ray of this frame
// met a moving instance or a changed emitter in the 3×3 neighborhood (GI rays find them sparsely, so one is
// enough; shadow rays need kDirectMarks), otherwise
// those of the reprojected pixel minus 1. A shadow ray and a GI ray mark their own light alone: beside
// something that moves, still shadows keep their long history. Unblocked light from a moving emitter has ages
// of its own (kSmoothFrames), under which it averages more frames.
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
    bool indirect = false;
    uint edges = 0;
    uint smooth = 0;
    uint uncovered = 0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 q = int2(id.xy) + int2(dx, dy);
            if (all(q >= 0) && all(q < extent))
            {
                uint marks = uint(gStorageTextures[p.emission][uint2(q)].a);
                edges += (marks & kSignalDynamicDirect) != 0 ? 1 : 0;
                smooth += (marks & kSignalMovingEmitter) != 0 ? 1 : 0;
                uncovered += (marks & kSignalUncovered) != 0 ? 1 : 0;
                indirect = indirect || (marks & kSignalDynamicIndirect) != 0;
            }
        }
    }
    int2 previous = int2(floor(previousUnjitteredPixel(frame, id.xy, gStorageTextures[p.motion][id.xy].xy)));
    bool seen = p.reset == 0 && all(previous >= 0) && all(previous < int2(frame.prevInternalExtent));
    // Few pixels draw an emitter that lights up while it is small, and those that do not would stay dark dots
    // under their long histories: the marks of the brightened ones reach further.
    // Where a large one goes on or off, the mean of their samples tells.
    bool switched = seen && (frame.flags & kFrameLampsSwitched) != 0 && p.directHistory != kNoDirectHistory;
    uint brightened = 0;
    float2 light = float2(0.0);
    float2 held = float2(0.0);
    float3 squares = float3(0.0); // Of the differences between the two, and their count.
    for (uint i = 0; i < kBrightenedTaps && (frame.flags & kFrameLampsChanged) != 0; ++i)
    {
        float angle = 2.39996323 * float(i);
        int2 q = int2(id.xy) + int2(round(kBrightenedRadius * sqrt(float(i) / float(kBrightenedTaps)) * float2(cos(angle), sin(angle))));
        brightened += all(q >= 0) && all(q < extent) && signalMarked(p.emission, uint2(q), kSignalBrightened) ? 1 : 0;
        int2 there = previous + q - int2(id.xy);
        if (switched && all(min(q, there) >= 0) && all(q < extent) &&
            all(there < int2(frame.prevInternalExtent)))
        {
            float2 now = float2(luminance(gStorageTextures[p.direct][uint2(q)].rgb),
                                luminance(gStorageTextures[p.diffuse][uint2(q)].rgb));
            float2 before = frame.exposureRatio *
                            float2(luminance(gStorageTextures[p.directHistory][uint2(there)].rgb),
                                   luminance(gStorageTextures[p.diffuseHistory][uint2(there)].rgb));
            light += now;
            held += before;
            squares += float3((now - before) * (now - before), 1.0);
        }
    }
    uint2 ages = uint2(0);
    if (seen)
    {
        ages = unpackAges(gStorageTextures[p.ageIn][uint2(previous)].x);
        ages.x = ages.x == kUncoveredAge || ages.x == kUncoveredAge + 1 ? 0 : max(ages.x, 1) - 1;
        ages.y = ages.y == kUncoveredAge ? 0 : max(ages.y, 1) - 1;
    }
    // What moves also shades the light of other, dimmer emitters: a few such rays do not make an edge.
    bool2 marked = bool2(edges >= kDirectMarks && 3 * edges >= smooth, indirect);
    // A restarted filter holds no light from before the motion.
    ages = select(marked && p.reset == 0, uint2(kDynamicFrames), ages);
    if ((smooth >= kDirectMarks || brightened >= kBrightenedMarks) && p.reset == 0 && !shadowsMove(ages.x))
    {
        ages.x = kSmoothFrames;
    }
    // The light is new here, and still from now on: its history starts over instead of growing out of the
    // dark one, which took 100 frames. The light that it reflects follows over some frames.
    if (uncovered >= kDirectMarks && p.reset == 0 && !shadowsMove(ages.x))
    {
        ages = uint2(kUncoveredAge, kDynamicFrames);
    }
    // Histories that are far off start over, too.
    float2 difference = abs(held - light);
    float2 noise = sqrt(max(squares.xy - difference * difference / max(squares.z, 1.0), 0.0));
    bool2 clear = difference > kSwitchedSigmas * noise && difference > kSwitchedShare * held;
    ages = select(clear || held > kDimmed * light || light > kLit * held, uint2(kUncoveredAge), ages);
    gStorageTextures[p.ageOut][id.xy] = float4(packAges(ages), 0.0, 0.0, 0.0);
}
