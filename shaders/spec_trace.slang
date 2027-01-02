// SPDX-License-Identifier: Apache-2.0
// Glossy and mirror indirect specular (docs/rendering.md §5.3) on pixels with a lobe below the
// roughness cutoff, base or clearcoat (§3.1): one VNDF-sampled reflection ray of one of them, whose
// hit sends back one NEE sample (kMirrorNeeSamples on mirror lobes) plus vertexIndirect. The first
// hit adds no emission, which direct_light owns, except on mirror lobes (§4.3): DI leaves them out, so
// the exact reflection collects emitters, sun disks and sky itself, with no MIS. A miss adds the
// sky below kSkyGlossyRoughness, where DI leaves the sky out too (it shares an environment map by MIS),
// and nothing above it. Rougher lobes take their light from the GI sample instead.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";
import "common/emitters.slang";
import "common/environment.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/gbuffer.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/light_shafts.slang";
import "common/lights.slang";
import "common/path.slang";
import "common/radiance_cache.slang";
import "common/random.slang";
import "common/ray_queue.slang";
import "common/smooth_glass.slang";
import "common/light_samples.slang";
import "common/indirect.slang";
import "common/sampling.slang";
import "common/toon_history.slang"; // HistorySurface

[[vk::push_constant]] ConstantBuffer<SpecTraceParams> gParams;

static const float kSpecTextureLod = 0.0;
static const float kFootprintCells = 6.0;
static const float kGlossyFootprintCells = 12.0;
static const uint kMirrorFogTaps = 8; // A single one reads a froxel's own noise
static const float kCachedRoughness = 0.1; // From which on a lobe is too wide to show the cells of the cache.
static const uint kMirrorNeeSamples = 2; // Each picks a lamp among kVertexLightDraws.

// The cache lookup jitter for hit x (vertexIndirect), meters: the reflection's ray cone at x, from
// the pixel cone widened by the receiver's curvature (twice the geometric normal change to the
// neighbouring pixels) and by the sampled lobe, against kFootprintCells cells of x's level
// (kGlossyFootprintCells for a sampled glossy lobe; docs/rendering.md §5.1). A narrower cone
// reads one cell for many pixels and frames: a mirror shows the cells of a sparsely trained region
// as stable blobs (#120), and a convex glossy reflector shows their slowly drifting errors, which
// correlate over several cells, as bright patches (#183).
float lookupJitter(FrameConstants* frame, uint2 pixel, DiReceiver r, PathVertex x, float lobeSpread)
{
    float2 center = float2(pixel) + 0.5;
    float pixelSpread = length(cameraRay(frame, center + float2(1.0, 0.0)) - cameraRay(frame, center));
    float curvature = 0.0;
    for (uint axis = 0; axis < 2; ++axis)
    {
        uint2 neighbour = min(pixel + uint2(axis == 0 ? 1 : 0, axis), frame.extent - 1);
        if (gStorageTextures[gParams.gbuffer.position][neighbour].w > 0.0)
        {
            float3 n = gStorageTextures[gParams.gbuffer.geometric][neighbour].xyz;
            curvature = max(curvature, length(n - reflect(r.geometric, r.mirror)));
        }
    }
    float t = length(x.position - r.position);
    float width = pixelSizeAt(frame, center, r.position) + (pixelSpread + 2.0 * curvature + lobeSpread) * t;
    float cells = (lobeSpread > 0.0 ? kGlossyFootprintCells : kFootprintCells) * kCacheCellSize *
                  exp2(float(cacheBaseLevel(frame, x.position)));
    return 0.5 * max(cells - width, 0.0);
}

// What a mirror at `pixel` shows, for the network: where the image of its hit is and how it moves. The image is as far
// behind a flat mirror as the hit is in front, and nearer behind a convex one, by the curvature of the normals around
// the pixel (the mirror equation). `mirror` and `hit`: what the camera ray and its reflection meet, `t` metres apart.
// Returns false on thin or sharply curved chrome (where the reflection has no coherent image parallax across pixels,
// and overwriting depth/motion with it would break network_steady).
bool reflectedImage(FrameConstants* frame, uint2 pixel, DiReceiver r, HistorySurface mirror, HistorySurface hit,
                    float t, out float4 outImage)
{
    outImage = float4(0.0);
    float curvature = 0.0;
    float ownDepth = length(r.position);
    for (uint axis = 0; axis < 2; ++axis)
    {
        int2 step = axis == 0 ? int2(1, 0) : int2(0, 1);
        int2 next = int2(pixel) + step;
        next = all(next < int2(frame.extent)) ? next : max(int2(pixel) - step, int2(0));
        float4 position = gStorageTextures[gParams.gbuffer.position][next];
        if (position.w <= 0.0 || abs(position.w - ownDepth) > 0.05 * max(ownDepth, 1e-3))
        {
            return false;
        }
        float3 nNext = gStorageTextures[gParams.gbuffer.normal][next].xyz;
        if (dot(nNext, r.material.normal) < 0.98)
        {
            return false;
        }
        float3 apart = position.xyz - r.position;
        float3 turn = nNext - r.material.normal;
        curvature += 0.5 * dot(turn, apart) / max(dot(apart, apart), 1e-12);
    }
    if (abs(curvature) > 2.0)
    {
        return false;
    }
    float behind = t / max(1.0 + 2.0 * curvature * t, 0.2);
    float3 image = r.position - r.v * behind;
    HistorySurface mirrorBefore = beforeMotion(frame, mirror);
    float3 hitBefore = hit.instance != kInvalidInstance ? beforeMotion(frame, hit).position : hit.position;
    float3 now = hit.position - 2.0 * dot(hit.position - mirror.position, mirror.normal) * mirror.normal;
    float3 then = hitBefore - 2.0 * dot(hitBefore - mirrorBefore.position, mirrorBefore.normal) * mirrorBefore.normal;
    float3 before = image + (then - now) * (behind / t);
    float distance = length(image - cameraRayOrigin(frame, float2(pixel) + 0.5));
    outImage = float4(reprojectedMotion(frame, pixel, image, before), min(distance, kFarImage));
    return true;
}

// The reflection at `pixel`, and the kernel that finishes it.
Tier reflection<let kTier : Tier>(FrameConstants* frame, uint2 pixel)
{
    bool extended;
    GBufferPixel g = loadCoreGBuffer(frame, gParams.gbuffer, pixel, extended);
    if (kTier == Tier.Quick && extended) // So Tier.Shade gets none, and need not look.
    {
        return Tier.Full;
    }
    if (kTier == Tier.Full && extended)
    {
        extendMaterial(frame, gParams.gbuffer, pixel, g);
    }
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, g);
    if (!r.valid || roughSpecular(r))
    {
        return kTier;
    }
    Random random = Random(pixel, frame.frameIndex, kRandomSpecTrace);
    // One ray for the smooth lobes, base or clearcoat, picked by their albedos (§3.1).
    BsdfLobes lobes = r.lobes;
    float3 n = r.material.normal;
    float nv = dot(n, r.v);
    bool baseSmooth = tracesBase(lobes) && nv > kBsdfMinCos;
    bool coatSmooth = lobes.coat > 0.0 && lobes.coatRoughness < kSpecTraceMaxRoughness &&
                      dot(lobes.coatNormal, r.v) > kBsdfMinCos;
    float baseWeight = baseSmooth ? luminance(baseSpecularAlbedo(lobes, nv)) : 0.0;
    float coatWeight = coatSmooth ? coatAlbedo(lobes) : 0.0;
    if (!(baseWeight + coatWeight > 0.0))
    {
        return kTier;
    }
    float coatChance = coatWeight / (baseWeight + coatWeight);
    // Draws only when both lobes are smooth, so uncoated materials keep their random sequence.
    bool coat = coatChance >= 1.0 || (coatChance > 0.0 && random.next() < coatChance);
    float chance = coat ? coatChance : 1.0 - coatChance;
    float3 lobeNormal = coat ? lobes.coatNormal : n;
    float lobeRoughness = coat ? lobes.coatRoughness : baseRoughness(lobes);
    bool mirror = lobeRoughness < kMirrorRoughness;
    lobes.baseSpecularOn = coat ? 0.0 : 1.0;
    lobes.coatOn = coat ? 1.0 : 0.0;
    lobes.sheenOn = 0.0;
    float3 origin = offsetRayOrigin(r.position, r.geometric);
    float3 direction;
    float3 weight;
    float pdf = 0.0;        // Of a sampled glossy lobe.
    float lobeSpread = 0.0; // Radians: its cone.
    if (mirror)
    {
        direction = reflect(-r.v, lobeNormal);
        weight = (coat ? float3(coatAlbedo(lobes)) : baseSpecularAlbedo(lobes, nv)) / chance;
    }
    else
    {
        direction = coat ? sampleCoatDirection(lobes, r.v, random.next2())
                         : reflect(-r.v, sampleBaseNormal(lobes, n, r.v, random.next2()));
        pdf = coat ? coatReflectionPdf(lobes, r.v, direction) : baseReflectionPdf(lobes, n, r.v, direction);
        weight = pdf > 0.0 ? evaluateLobes(lobes, n, r.v, direction).specular / (pdf * chance) : float3(0.0);
        lobeSpread = rsqrt(max(pdf, 1e-6));
    }
    if (dot(direction, r.geometric) <= 0.0 || dot(direction, lobeNormal) <= kBsdfMinCos || all(weight <= 0.0))
    {
        return kTier;
    }
    PathVertex x = {};
    bool found;
    float3 through = float3(1.0); // What a reflection shows behind glass; the glass itself sends back next to nothing.
    float3 away = direction;
    float3 radiance = float3(0.0);
    HistorySurface hit = {origin + direction * kFarImage, float3(0.0), kInvalidInstance};
    if (kTier != Tier.Full)
    {
        Path path = {origin, direction, through, false, 0};
        Passed passed;
        // The quick kernel does not look for the lamps in a mirror, and finishes none.
        Tier tier = mirror && kTier != Tier.Quick
                           ? traceThrough<kTier, true>(frame, path, kSpecTextureLod, random, passed)
                           : traceThrough<kTier, false>(frame, path, kSpecTextureLod, random, passed);
        if (tier != kTier)
        {
            return tier;
        }
        found = passed.opaque;
        if (kTier == Tier.Quick && mirror && !found)
        {
            return Tier.Shade;
        }
        x = passed.x;
        radiance = passed.light;
        through = path.throughput;
        away = path.direction;
        if (passed.hit)
        {
            hit = HistorySurface(passed.surface.position, passed.surface.geometricNormal, passed.instance);
        }
    }
    else
    {
        found = traceVertex(frame, origin, direction, kSpecTextureLod, kRayMaskAll, x);
        radiance = mirror ? mirrorEmission(frame, origin, direction, found, x, 0.0) : float3(0.0);
        if (found)
        {
            hit = HistorySurface(x.position, x.geometric, x.instance);
        }
    }
    x.mirrorSide = x.mirrorSide && !mirror; // DI left the mirror lobe out.
    bool shows = mirror && chance >= 1.0 && gParams.image != kNoSignal && all(r.mirror == 0.0);
    if (shows)
    {
        uint instance = gStorageTexturesUint[gParams.gbuffer.visibility][pixel].x;
        float4 mirrorImg;
        shows = reflectedImage(frame, pixel, r, HistorySurface(r.position, lobeNormal, instance), hit,
                               max(length(hit.position - r.position), 1e-3), mirrorImg);
        if (shows)
        {
            gStorageTextures[gParams.image][pixel] = mirrorImg;
        }
    }
    bool shade = found;
    if (kTier == Tier.Full && found && x.lobes.dielectric > 0.0)
    {
        float3 light;
        shade = followInterfaces(frame, kSpecTextureLod, random, x, light, through, mirror);
        radiance += light;
    }
    float jitter = lookupJitter(frame, pixel, r, x, lobeSpread);
    float3 lookup = jitteredLookup(x.position, x.geometric, jitter, random);
    float3 cached = float3(0.0);
    if (shade && lobeRoughness >= kCachedRoughness && cachedLight(frame, x, lookup, cached))
    {
        radiance += through * cached;
    }
    else if (kTier == Tier.Quick && shade)
    {
        return cachedIndirect(frame, x, lookup, cached) ? Tier.Shade : Tier.Full;
    }
    else if (shade)
    {
        // The light selection of a single NEE sample (sun, sky or emitter) shows as grain in a mirror, whose
        // image the network keeps sharp: average kMirrorNeeSamples.
        uint samples = mirror ? kMirrorNeeSamples : 1;
        float3 direct = float3(0.0);
        float share = kTier == Tier.Full ? continuationSpecularShare(x) : 0.0;
        for (uint k = 0; k < samples; ++k)
        {
            direct += vertexDirect(frame, x, random, share);
        }
        radiance += through * (direct / float(samples));
        if (kTier == Tier.Full)
        {
            radiance += through * vertexIndirect(frame, x, kSpecTextureLod, jitter, random, true);
        }
        else if (cachedIndirect(frame, x, lookup, cached))
        {
            radiance += through * cached;
        }
    }
    else if (!found && !mirror)
    {
        // Lobes below kSkyGlossyRoughness take the sky from this ray; DI leaves it out, but for its
        // share of an environment map (§4.3).
        radiance += through * (lobeRoughness < kSkyGlossyRoughness
                                   ? environmentRadiance(frame, away) * powerHeuristic(pdf, glossySkyPdf(frame, away))
                                   : missRadiance(frame, away));
    }
    float distance = found ? length(x.position - origin) : kSkyDistance;
    if (mirror && (frame.flags & kFrameLightShafts) != 0)
    {
        // The shafts in a mirror come from their maps, as in light_compose: read from the froxels, they were
        // blobs that crawled over the glass.
        float transmittance = fogTransmittance(frame, origin, direction, distance);
        radiance = radiance * transmittance +
                   softFogAlong(frame, gParams.fogSourceSoft, origin, direction, distance, transmittance, 0.5,
                                kMirrorFogTaps) +
                   lightShafts(frame, gParams.shafts, origin, direction, distance, kShaftStep, shaftOffset(frame, pixel));
    }
    else
    {
        radiance = fogAlong(frame, origin, direction, distance, radiance, mirror ? 0.5 : random.next(),
                            mirror ? kMirrorFogTaps : 1);
    }
    float3 value = weight * radiance;
    if (all(isfinite(value)))
    {
        addSpecular(gParams.signals, pixel, value, frame.exposure, shows ? 1.0 : 0.0);
    }
    return kTier;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void specQuickMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent) || (frame.flags & kFrameIndirectLighting) == 0)
    {
        return;
    }
    Tier tier = reflection<Tier.Quick>(frame, id.xy);
    if (tier != Tier.Quick)
    {
        enqueue(gParams.queue, tier, id.xy);
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void specShadeMain(uint3 id : SV_DispatchThreadID)
{
    uint2 pixel;
    if (dequeue(gParams.queue, Tier.Shade, id.x, pixel))
    {
        reflection<Tier.Shade>(gParams.frame, pixel);
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void specTraceMain(uint3 id : SV_DispatchThreadID)
{
    uint2 pixel;
    if (dequeue(gParams.queue, Tier.Full, id.x, pixel))
    {
        reflection<Tier.Full>(gParams.frame, pixel);
    }
}
