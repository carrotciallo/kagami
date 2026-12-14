// SPDX-License-Identifier: Apache-2.0
// Radiance cache training and resolve (docs/rendering.md §5.1).
// - cache_update: one training path per 8x8 pixel tile, from a random pixel of the tile, with up
//   to kTrainingBounces bounces, each following the diffuse or the specular lobe in proportion to
//   their albedos. Each hit takes one NEE sample; the last vertex continues through
//   vertexIndirect on a cache miss, with the reference path tracer's Russian roulette, so a cold
//   cache trains on full paths instead of one bounce deep. Every vertex the path left deposits
//   its estimate of the indirect diffuse radiance it sends back, reflected and, for thin-walled
//   diffuse transmitters, transmitted from behind (§3.1): zero, still counted, when it followed the
//   specular lobe.
// - cache_resolve: one thread per slot folds the staging sums into an EMA capped at
//   kCacheMaxSamples, clears them, and evicts slots unused for kCacheEvictFrames frames.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/gbuffer.slang";
import "common/material.slang";
import "common/geometry.slang";
import "common/path.slang";
import "common/radiance_cache.slang";
import "common/random.slang";

static const uint kTrainingBounces = 4;
static const float kTrainingTextureLod = 2.0;

struct TrainingVertex
{
    float3 position;
    float3 geometric;
    float3 weight;  // Path throughput of the lobe followed, divided by its selection probability.
    float3 throughput; // Interfaces crossed after this bounce, not part of the far cell's deposit.
    bool diffuse;   // The lobe followed was a diffuse one, reflection or transmission.
    bool cacheable;
};

[[vk::push_constant]] ConstantBuffer<CacheUpdateParams> gUpdate;

void cacheUpdate<let kGlass : bool>(uint3 id)
{
    FrameConstants* frame = gUpdate.frame;
    if (any(id.xy >= (frame.extent + 7) / 8) || (frame.flags & kFrameIndirectLighting) == 0)
    {
        return;
    }
    Random random = Random(id.xy, frame.frameIndex, 6);
    uint2 pixel = min(id.xy * 8 + uint2(random.next2() * 8.0), frame.extent - 1);
    GBufferPixel g = loadGBuffer(frame, gUpdate.gbuffer, pixel);
    if (!g.valid)
    {
        return;
    }
    TrainingVertex path[kTrainingBounces] = {};
    float3 lit[kTrainingBounces] = {}; // Direct light the next vertex sends back.
    float3 position = g.position;
    float3 geometric = g.geometricNormal;
    float3 normal = g.material.normal;
    float3 v = -normalize(g.position);
    BsdfLobes lobes = decompose(frame.bsdfLuts, g.material, v, false);
    bool cacheable = true; // The camera sees front faces or double-sided ones.
    float3 tail = float3(0.0); // Indirect radiance the last vertex sends back.
    uint count = 0;
    bool cont = false; // Past kTrainingBounces: full-path continuation on a cache miss.
    float3 contTail = float3(0.0);
    float3 contThroughput = float3(1.0);
    for (uint k = 0; k < kMaxIndirectBounces; ++k)
    {
        float3 direction = normal;
        bool behind = false;
        if (cont)
        {
            float3 cached = float3(0.0);
            bool missing = false;
            if (cacheable)
            {
                missing = !cacheLookup(frame, position, geometric, cached);
            }
            float3 specular = specularAlbedo(lobes, dot(normal, v));
            float3 diffuse = layeredDiffuse(lobes) + layeredTransmission(lobes);
            bool smoothCoat = lobes.coat > 0.0 && lobes.coatRoughness < kSpecTraceMaxRoughness;
            bool rough = baseRoughness(lobes) >= kSpecTraceMaxRoughness && !smoothCoat &&
                         all(diffuse > kMinCacheDiffuse);
            if (rough && !missing)
            {
                tail = contTail + contThroughput * cached * (1.0 + specular / diffuse);
                break;
            }
            float share = rough ? 0.0 : specularShare(specular, lobes);
            if (rough || random.next() >= share)
            {
                if (!missing || !any(diffuse > 0.0))
                {
                    tail = contTail + contThroughput * cached;
                    break;
                }
                float back = diffuseTransmissionShare(lobes);
                behind = back > 0.0 && random.next() < back;
                direction = behind ? sampleDiffuseDirection(-normal, -geometric, random.next2())
                                   : sampleDiffuseDirection(normal, geometric, random.next2());
                float3 weight = behind ? layeredTransmission(lobes) / back
                                       : layeredDiffuse(lobes) / (1.0 - back);
                weight *= rough ? 1.0 + specular / diffuse : float3(1.0 / (1.0 - share));
                contThroughput *= weight;
            }
            else
            {
                float3 weight;
                if (!sampleSpecularLobe(lobes, normal, geometric, v, random, direction, weight))
                {
                    tail = contTail + contThroughput * cached;
                    break;
                }
                // The cached diffuse light counts on both lobes (vertexIndirect).
                contTail += contThroughput * cached;
                contThroughput *= weight / share;
            }
            if (!surviveIndirect(k, random, contThroughput))
            {
                tail = contTail;
                break;
            }
        }
        else
        {
            if (k >= kTrainingBounces)
            {
                tail = float3(0.0);
                break;
            }
            float share = specularShare(specularAlbedo(lobes, dot(normal, v)), lobes);
            path[k].position = position;
            path[k].geometric = geometric;
            path[k].cacheable = cacheable;
            lit[k] = float3(0.0);
            path[k].throughput = float3(1.0);
            path[k].diffuse = random.next() >= share;
            if (path[k].diffuse)
            {
                // Draws only for diffuse transmitters, so other materials keep their random sequence.
                float back = diffuseTransmissionShare(lobes);
                behind = back > 0.0 && random.next() < back;
                direction = behind ? sampleDiffuseDirection(-normal, -geometric, random.next2())
                                   : sampleDiffuseDirection(normal, geometric, random.next2());
                path[k].weight = behind ? layeredTransmission(lobes) / ((1.0 - share) * back)
                                        : layeredDiffuse(lobes) / ((1.0 - share) * (1.0 - back));
            }
            else if (sampleSpecularLobe(lobes, normal, geometric, v, random, direction, path[k].weight))
            {
                path[k].weight /= share;
            }
            else
            {
                path[k].weight = float3(0.0); // Absorbed; the vertex still deposits its zero.
                count = k + 1;
                break;
            }
            count = k + 1;
        }
        PathVertex x;
        // A ray out of the back of the G-buffer pixel first undoes its pull towards the camera.
        float3 origin = behind ? offsetRayOrigin(k == 0 && !cont ? position / (1.0 - kGBufferPullback) : position, -geometric)
                               : offsetRayOrigin(position, geometric);
        if (!traceVertex(frame, origin, direction, kTrainingTextureLod, kRayMaskAll, x))
        {
            tail = cont ? contTail + (contThroughput * missRadiance(frame, direction))
                        : missRadiance(frame, direction);
            break;
        }
        float3 light = float3(0.0);
        if (!cont && kGlass && !followInterfaces(frame, kTrainingTextureLod, random, x, light, path[k].throughput))
        {
            lit[k] = light;
            break;
        }
        float3 direct = vertexDirect(frame, x, random);
        if (!cont)
        {
            lit[k] = light + path[k].throughput * direct;
            if (!x.cacheable)
            {
                tail = float3(0.0);
                break;
            }
            if (k + 1 == kTrainingBounces)
            {
                cont = true;
                contTail = float3(0.0);
                contThroughput = float3(1.0);
            }
        }
        else
        {
            contTail += contThroughput * direct;
            if (x.lobes.dielectric > 0.0)
            {
                float3 cached = float3(0.0);
                if (x.cacheable && cacheLookup(frame, x.position, x.geometric, cached))
                {
                    // The cached diffuse light counts on both lobes (vertexIndirect).
                    contTail += contThroughput * cached;
                }
                tail = contTail;
                break;
            }
            if (k + 1 == kMaxIndirectBounces)
            {
                tail = contTail;
                break;
            }
        }
        position = x.position;
        geometric = x.geometric;
        normal = x.material.normal;
        v = x.v;
        lobes = x.lobes;
        cacheable = x.cacheable;
    }
    for (int k = int(count) - 1; k >= 0; --k)
    {
        tail = path[k].weight * (lit[k] + path[k].throughput * tail);
        if (path[k].cacheable)
        {
            cacheDeposit(frame, gUpdate.staging, path[k].position, path[k].geometric,
                         path[k].diffuse ? tail : float3(0.0));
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
    CacheStaging staging = gResolve.staging[index];
    CacheSlot s = frame.radianceCache[index];
    if (staging.count == 0)
    {
        if (s.fingerprint != 0 && frame.frameIndex - s.lastUsed > kCacheEvictFrames)
        {
            frame.radianceCache[index] = (CacheSlot)0;
        }
        return;
    }
    float n = float(staging.count);
    float3 mean = float3(staging.red, staging.green, staging.blue) / (kCacheFixedScale * frame.exposure * n);
    float previous = float(slotCount(s));
    float alpha = max(n / (previous + n), 1.0 / float(kCacheMaxSamples));
    float3 radiance = lerp(slotRadiance(s), mean, alpha);
    uint samples = min(slotCount(s) + staging.count, kCacheMaxSamples);
    s.radianceRG = packHalfPair(radiance.rg);
    s.radianceB = packHalfPair(float2(radiance.b, 0.0)) | (samples << 16);
    s.lastUsed = frame.frameIndex;
    frame.radianceCache[index] = s;
    gResolve.staging[index] = (CacheStaging)0;
}
