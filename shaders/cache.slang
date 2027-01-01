// SPDX-License-Identifier: Apache-2.0
// Radiance cache training and resolve (docs/rendering.md §5.1).
// - cache_update: one training path per CacheUpdateParams::tile, 8x8 pixels or 4x4 while the cache
//   is new, from a random pixel of the tile, with up to kTrainingBounces bounces, each following
//   the diffuse or the specular lobe in proportion to their albedos. Each hit takes one NEE sample;
//   the last vertex continues as in vertexIndirect (continueIndirect) on a cache miss, with the
//   reference path tracer's Russian roulette, so a cold cache trains on full paths instead of one
//   bounce deep. Every vertex the path left deposits its estimate of the indirect diffuse radiance
//   it sends back, reflected and, for thin-walled diffuse transmitters, transmitted from behind
//   (§3.1): zero, still counted, when it followed the specular lobe. Training segments carry the
//   froxel fog (§4.5): its attenuation and the previous frame's in-scattering, or without one
//   this frame's.
// - cache_resolve: one thread per slot folds the staging sums into an EMA capped at
//   kCacheMaxSamples, clears them, and evicts slots unused for kCacheEvictFrames frames. With fog,
//   new samples weigh kFogNewWeight times the old ones: the fog and the cache light each other, so
//   early samples lack bounces (§4.5). While instances move, every cell loses a share of its count
//   each frame: a fine cell gets a sample every few frames and held its old light for seconds. Its
//   lookups then take most of their samples from the coarser cells, which refresh within a few frames.
//   It also finds the bound of the next frame's rays (common/light_bound.slang).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/fog.slang";
import "common/gbuffer.slang";
import "common/material.slang";
import "common/geometry.slang";
import "common/light_bound.slang";
import "common/path.slang";
import "common/radiance_cache.slang";
import "common/random.slang";

static const float kFogNewWeight = 4.0;
static const float kMaxHalf = 65504.0;
static const uint kTrainingBounces = 4;
static const float kTrainingTextureLod = 2.0;

struct TrainingVertex
{
    float3 position;
    float3 geometric;
    float3 weight;  // Path throughput of the lobe followed, divided by its selection probability.
    float3 throughput; // Interfaces crossed after this bounce, not part of the far cell's deposit.
    float transmittance;  // The fog's along the segment to the next vertex.
    float3 inScattered;   // The fog's light along that segment.
    bool diffuse;   // The lobe followed was a diffuse one, reflection or transmission.
    bool cacheable;
};

[[vk::push_constant]] ConstantBuffer<CacheUpdateParams> gUpdate;

// The probability that a training path leaves x along its specular lobes.
float trainingSpecularShare(PathVertex x)
{
    return specularShare(specularAlbedo(x.lobes, dot(x.material.normal, x.v)), x.lobes);
}

void cacheUpdate<let kGlass : bool>(uint3 id)
{
    FrameConstants* frame = gUpdate.frame;
    if (any(id.xy >= (frame.extent + gUpdate.tile - 1) / gUpdate.tile) || (frame.flags & kFrameIndirectLighting) == 0)
    {
        return;
    }
    Random random = Random(id.xy, frame.frameIndex, kRandomCacheUpdate);
    uint2 pixel = min(id.xy * gUpdate.tile + uint2(random.next2() * float(gUpdate.tile)), frame.extent - 1);
    GBufferPixel g = loadGBuffer(frame, gUpdate.gbuffer, pixel);
    if (!g.valid)
    {
        return;
    }
    TrainingVertex path[kTrainingBounces] = {};
    float3 lit[kTrainingBounces] = {}; // Direct light the next vertex sends back.
    PathVertex x = (PathVertex)0;
    x.position = g.position;
    x.geometric = g.geometricNormal;
    x.v = g.v;
    x.material = g.material;
    x.lobes = decompose(frame.bsdfLuts, g.material, x.v, false);
    x.cacheable = true; // The camera sees front faces or double-sided ones.
    // Indirect radiance the last training vertex sends back: the continuation from it, or what
    // ended the path earlier.
    IndirectPath tail = { float3(0.0), float3(1.0), kTrainingBounces, false, float3(0.0) };
    uint count = 0;
    // One loop, so that training and continuation share one traceVertex and one vertexDirect call
    // site (IndirectPath). gatherIndirect ends the continuation before the loop bound does.
    for (uint k = 0; k <= kMaxIndirectBounces; ++k)
    {
        bool training = k < kTrainingBounces;
        float3 direction;
        bool behind = false;
        float specularPdf = 0.0;
        if (training)
        {
            float share = trainingSpecularShare(x);
            path[k].position = x.position;
            path[k].geometric = x.geometric;
            path[k].cacheable = x.cacheable;
            path[k].throughput = float3(1.0);
            path[k].transmittance = 1.0;
            path[k].inScattered = float3(0.0);
            path[k].diffuse = random.next() >= share;
            count = k + 1;
            if (path[k].diffuse)
            {
                // Draws only for diffuse transmitters, so other materials keep their random sequence.
                float back = diffuseTransmissionShare(x.lobes);
                behind = back > 0.0 && random.next() < back;
                direction = behind ? sampleDiffuseDirection(-x.material.normal, -x.geometric, random.next2())
                                   : sampleDiffuseDirection(x.material.normal, x.geometric, random.next2());
                path[k].weight = behind ? layeredTransmission(x.lobes) / ((1.0 - share) * back)
                                        : layeredDiffuse(x.lobes) / ((1.0 - share) * (1.0 - back));
            }
            else if (sampleSpecularLobe(x.lobes, x.material.normal, x.geometric, x.v, random, direction,
                                        path[k].weight, specularPdf))
            {
                path[k].weight /= share;
                specularPdf *= share;
            }
            else
            {
                path[k].weight = float3(0.0); // Absorbed; the vertex still deposits its zero.
                break;
            }
        }
        else if (!continueIndirect(frame, x, 0.0, tail, random, direction, behind, specularPdf))
        {
            break;
        }
        // A ray out of the back of the G-buffer pixel starts behind it.
        float3 origin = behind ? offsetRayOrigin(k == 0 ? gbufferBackPosition(x.position, x.geometric, g.lodOffset) : x.position, -x.geometric, x.vertexScale)
                               : offsetRayOrigin(x.position, x.geometric, x.vertexScale);
        float3 from = x.position;
        EmitterMix mix = x.mix;
        bool found = traceVertex(frame, origin, direction, kTrainingTextureLod, kRayMaskAll, x);
        float3 emitters = reflectedEmitters(frame, mix, from, direction, specularPdf, found, x);
        if (training)
        {
            // The fog along the segment: its attenuation, and the in-scattering of the previous
            // frame's froxel volume, or of this frame's where there is no history.
            bool current = gUpdate.fogSource == frame.fogSource;
            FroxelVolumes volumes = { gUpdate.fogSource, gUpdate.fogSourceDirection, gUpdate.fogSourceIndirect,
                                      current ? frame.exposure : frame.exposure / frame.exposureRatio,
                                      current ? frame.fogRange : frame.prevFogRange };
            float reach = found ? x.distance : kSkyDistance;
            path[k].transmittance = fogTransmittance(frame, origin, direction, reach);
            path[k].inScattered =
                fogAlongIn(frame, volumes, origin, direction, reach, float3(0.0), random.next());
        }
        if (!found)
        {
            tail.radiance += tail.throughput * emitters;
            break;
        }
        float3 light = float3(0.0);
        if (kGlass && training && !followInterfaces(frame, kTrainingTextureLod, random, x, light, path[k].throughput))
        {
            lit[k] = emitters + light;
            break;
        }
        // The next segment's ray collects the emitters its specular lobes reach.
        float share = k + 1 < kTrainingBounces
                          ? (x.cacheable ? trainingSpecularShare(x) : 0.0)
                          : (x.lobes.dielectric <= 0.0 ? continuationSpecularShare(x) : 0.0);
        float3 direct = vertexDirect(frame, x, random, share, kIndirectLightAlpha);
        if (training)
        {
            lit[k] = emitters + light + path[k].throughput * direct;
            if (!x.cacheable)
            {
                break;
            }
        }
        else
        {
            tail.radiance += tail.throughput * emitters;
            if (!gatherIndirect(frame, x, direct, tail))
            {
                break;
            }
        }
    }
    float3 radiance = tail.radiance;
    for (int k = int(count) - 1; k >= 0; --k)
    {
        radiance = path[k].weight * (path[k].transmittance * (lit[k] + path[k].throughput * radiance) +
                                     path[k].inScattered);
        if (path[k].cacheable)
        {
            cacheDeposit(frame, gUpdate.staging, gUpdate.stagingExposure, path[k].position, path[k].geometric,
                         path[k].diffuse ? radiance : float3(0.0));
        }
    }
}

// As in gi_trace, the interface loop is a compile-time branch, so the opaque kernel's SPIR-V
// carries none of its ray queries (docs/rendering.md §3.1).
[shader("compute")]
[numthreads(8, 8, 1)]
void cacheUpdateMain(uint3 id : SV_DispatchThreadID)
{
    cacheUpdate<false>(id);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void cacheUpdateGlassMain(uint3 id : SV_DispatchThreadID)
{
    cacheUpdate<true>(id);
}

[[vk::push_constant]] ConstantBuffer<CacheResolveParams> gResolve;

[shader("compute")]
[numthreads(64, 1, 1)]
void cacheResolveMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gResolve.frame;
    uint index = id.x;
    if (index == 0)
    {
        resolveRayLightBound(frame);
    }
    if (index < kRegions)
    {
        resolveRayLightRegion(frame, index);
    }
    CacheStaging staging = gResolve.staging[index];
    CacheSlot s = frame.radianceCache[index];
    // Randomly rounded: a cell with few samples loses them too.
    uint old = slotCount(s);
    if (gResolve.kept < 1.0 && old > 0)
    {
        Random random = Random(uint2(index, 0), frame.frameIndex, kRandomCacheResolve);
        old = max(uint(float(old) * gResolve.kept + random.next()), min(old, gResolve.least));
    }
    if (staging.count == 0)
    {
        if (old != slotCount(s))
        {
            frame.radianceCache[index].radianceB = (s.radianceB & 0xFFFFu) | (old << 16);
        }
        if (s.fingerprint != 0 && frame.frameIndex - s.lastUsed > kCacheEvictFrames)
        {
            frame.radianceCache[index] = (CacheSlot)0;
        }
        return;
    }
    float n = float(min(staging.count, kCacheMaxDeposits));
    float3 mean = float3(staging.red, staging.green, staging.blue) / (kCacheFixedScale * gResolve.stagingExposure * n);
    float previous = float(old);
    float weight = fogActive(frame) ? kFogNewWeight : 1.0;
    float alpha = clamp(weight * n / (previous + n + weight - 1.0), 1.0 / float(kCacheMaxSamples), 1.0);
    // Capped at the largest finite f16: PackHalf2x16 may turn anything above into infinity (it does
    // not on RADV), and no later sample would bring the cell back from that.
    Random roundRandom = Random(uint2(index & 0xFFFFu, index >> 16), frame.frameIndex, kRandomCacheResolve);
    float3 radiance = min(lerp(slotRadiance(s), mean, alpha), kMaxHalf);
    radiance = float3(stochasticHalf(radiance.r, roundRandom.next()), stochasticHalf(radiance.g, roundRandom.next()),
                      stochasticHalf(radiance.b, roundRandom.next()));
    uint samples = min(old + uint(n), kCacheMaxSamples);
    s.radianceRG = packHalfPair(radiance.rg);
    s.radianceB = packHalfPair(float2(radiance.b, 0.0)) | (samples << 16);
    s.lastUsed = frame.frameIndex;
    frame.radianceCache[index] = s;
    gResolve.staging[index] = (CacheStaging)0;
}
