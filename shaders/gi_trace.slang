// SPDX-License-Identifier: Apache-2.0
// Indirect light (docs/rendering.md §5.2): one pixel of each block traces one ray, cosine-distributed or, for a
// share set by a glossy base lobe's albedo, a visible-normal reflection of that lobe; the hit's radiance towards the
// pixel is one NEE sample plus vertexIndirect, with no emission (direct_light owns the emitters, §4.1). The radiance
// cache ends the path. light_compose hands the light on to the pixels around (common/pixel_pick.slang).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/octahedral.slang";
import "common/signals.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/gbuffer.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/indirect.slang";
import "common/light_bound.slang";
import "common/path.slang";
import "common/pixel_pick.slang";
import "common/radiance_cache.slang";
import "common/ray_queue.slang";
import "common/smooth_glass.slang";
import "common/random.slang";
import "common/light_samples.slang";
import "common/sampling.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<GiTraceParams> gParams;

static const float kGiTextureLod = 2.0;
static const float kCacheMinReach = 4.0; // Shortest ray that ends in the cache, in cells.
// Firefly filter of mostly glossy receivers: a sample whose reflected light exceeds kFireflyRatio
// times the mean of the other glossy receivers in its subgroup, and kFireflyMinExposed in exposed
// luminance, is dropped. Diffuse receivers keep every sample: their outliers carry energy, and
// dropping them darkened narrow gaps by 6 %.
static const float kFireflyGlossyShare = 0.5;
static const float kFireflyRatio = 16.0;
static const float kFireflyMinExposed = 2.0;
static const float kLeastDiffuse = 0.002; // Albedo of what is not metal.

struct GiRay
{
    float3 direction;
    float pdf;       // Solid angle, of the mixture over both strategies; 0: no ray, no light.
    bool hit;        // False: the ray left the scene.
    float3 position; // Of the hit, camera-relative.
    float3 normal;   // Geometric normal of the hit, on the side the ray arrived from.
    float3 radiance; // From the hit, before the fog in front of it; of a miss, fog included.
};

// Share of the rays that sample the lamps at their hits all the same, for the cells there.
static const float kTrainingRays = 0.0625;

// The GI ray of `r`, over the lobes `gi` with a share `pGlossy` of visible-normal samples, and the kernel that
// finishes it: kTier where this one did.
Tier traceGi<let kTier : Tier>(FrameConstants* frame, DiReceiver r, BsdfLobes gi, float pGlossy, CacheStaging* staging,
                               inout Random random, out GiRay ray)
{
    ray = {};
    // A thin diffuse transmitter sends a share of its rays out through its back (§3.1).
    float back = diffuseTransmissionShare(r.lobes);
    float3 n = r.material.normal;
    // Draws only where a choice exists, so other materials keep their random sequence.
    bool specular = pGlossy > 0.0 && random.next() < pGlossy;
    bool behind = !specular && back > 0.0 && random.next() < back;
    float3 direction;
    if (specular)
    {
        direction = reflect(-r.v, sampleBaseNormal(gi, n, r.v, random.next2()));
    }
    else
    {
        direction = behind ? sampleDiffuseDirection(-n, -r.geometric, random.next2())
                           : sampleDiffuseDirection(n, r.geometric, random.next2());
    }
    float nl = dot(direction, n);
    float cosinePdf = (behind ? back * max(-nl, kBsdfMinCos) + (1.0 - back) * max(nl, 0.0)
                              : (1.0 - back) * max(nl, kBsdfMinCos) + back * max(-nl, 0.0)) /
                      kPi;
    // One-sample MIS over both strategies (Veach 1997): the mixture pdf of `direction`.
    float pdf = (1.0 - pGlossy) * cosinePdf + pGlossy * baseReflectionPdf(gi, n, r.v, direction);
    if (pdf <= 0.0 || (!behind && dot(direction, r.geometric) <= 0.0))
    {
        return kTier;
    }
    ray.direction = direction;
    ray.pdf = pdf;
    PathVertex x = {};
    float3 throughput = float3(1.0);
    bool training = random.next() < kTrainingRays;
    bool found;
    float3 away = direction;
    if (kTier != Tier.Full)
    {
        Path path = {receiverOrigin(r, direction), direction, throughput, false, 0};
        Passed passed;
        Tier tier = traceThrough<kTier, false>(frame, path, kGiTextureLod, random, passed);
        if (tier != kTier)
        {
            return tier;
        }
        found = passed.opaque;
        x = passed.x;
        throughput = path.throughput;
        away = path.direction;
        ray.hit = passed.hit;
        ray.position = passed.surface.position;
        ray.normal = passed.surface.geometricNormal;
    }
    else
    {
        found = traceVertex(frame, receiverOrigin(r, direction), direction, kGiTextureLod, kRayMaskAll, x);
        // The first interface, never a vertex through it.
        ray.hit = found;
        ray.position = x.position;
        ray.normal = x.geometric;
    }
    if (!found)
    {
        float3 sky = missRadiance(frame, away);
        ray.radiance = ray.hit ? throughput * sky
                               : fogAlong(frame, r.position, direction, kSkyDistance, sky, random.next());
        return kTier;
    }
    bool shade = true;
    if (kTier == Tier.Full && x.lobes.dielectric > 0.0)
    {
        shade = followInterfaces(frame, kGiTextureLod, random, x, ray.radiance, throughput);
    }
    if (shade)
    {
        // Next to a crease many pixels' rays end in the same few cells of the adjacent wall, and one
        // bright cell showed as a bright spot there: such paths go on.
        float reach = kCacheMinReach * kCacheCellSize * float(1u << cacheBaseLevel(frame, x.position));
        float3 light = float3(0.0);
        bool known = x.distance >= reach && cachedLight(frame, x, x.position, light);
        if (kTier == Tier.Quick && (training || !known))
        {
            return Tier.Shade;
        }
        if (kTier != Tier.Quick && (training || !known))
        {
            float3 direct = vertexDirect(frame, x, random, continuationSpecularShare(x), kIndirectLightAlpha);
            trainDirect(frame, staging, x, direct);
            if (!known)
            {
                // In fog the cells are trained by cache_update alone, whose segments carry it (§4.5).
                CacheStaging* trained = staging;
                if (fogActive(frame))
                {
                    trained = nullptr;
                }
                light = direct + vertexIndirect(frame, x, kGiTextureLod, x.distance < reach ? kSkipLookup : 0.0,
                                                random, true, trained);
            }
        }
        ray.radiance += throughput * light;
    }
    // Of the light a hit sends back, only the sun's image in a glossy surface exceeds the cap: at one
    // ray per pixel such caustics are fireflies.
    ray.radiance = min(ray.radiance, float3(kGiMaxRadiance));
    return kTier;
}

// The light `ray` brings to `r`, reflected by its lobes `gi`; zero for a firefly.
// The filter is a subgroup reduction, not groupshared memory: on RADV the group's LDS allocation
// cost gi_trace 0.23 ms (A4), as its ray queries keep their traversal stacks there.
BsdfValue reflectGi(FrameConstants* frame, DiReceiver r, BsdfLobes gi, float pGlossy, GiRay ray, inout Random random)
{
    BsdfValue v;
    v.diffuse = float3(0.0);
    v.specular = float3(0.0);
    if (ray.pdf > 0.0)
    {
        float3 radiance =
            ray.hit ? fogBetween(frame, r.position, ray.position, ray.radiance, random.next()) : ray.radiance;
        BsdfValue f = evaluateLobes(gi, r.material.normal, r.v, ray.direction);
        v.diffuse = f.diffuse * radiance / ray.pdf;
        v.specular = f.specular * radiance / ray.pdf;
    }
    if (pGlossy > kFireflyGlossyShare)
    {
        float c = ray.hit ? luminance(v.diffuse + v.specular) : 0.0;
        float n = float(WaveActiveCountBits(true)) - 1.0;
        float others = WaveActiveSum(c) - c;
        if (n > 0.0 && c > kFireflyRatio * others / n && c * frame.exposure > kFireflyMinExposed)
        {
            v.diffuse = float3(0.0);
            v.specular = float3(0.0);
        }
    }
    return v;
}

// The light of the block whose ray starts at `pixel`, and the kernel that finishes it.
Tier lightBlock<let kTier : Tier>(FrameConstants* frame, uint2 pixel, out BlockLight light)
{
    light = {};
    light.pixel = kNoBlockLight;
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
    if (!r.valid)
    {
        return kTier;
    }
    Random random = Random(pixel, frame.frameIndex, kRandomGiTrace);
    BsdfLobes gi = lobesOfGi(r.lobes);
    float pGlossy = glossyShare(r, gi);
    GiRay ray;
    Tier tier = traceGi<kTier>(frame, r, gi, pGlossy, gParams.cacheStaging, random, ray);
    if (tier != kTier)
    {
        return tier;
    }
    BsdfValue value = reflectGi(frame, r, gi, pGlossy, ray, random);
    float3 radiance = subsurfaceElsewhere(frame, r) ? value.specular : value.diffuse + value.specular;
    float3 tint = max(indirectTint(gParams.signals, pixel), float3(1e-4));
    light.light = radiance / tint;
    float diffuse = luminance(layeredDiffuse(gi) + layeredTransmission(gi));
    // Of metal the cache does not know the light.
    if (diffuse > kLeastDiffuse)
    {
        float specular = luminance(baseSpecularAlbedo(gi, dot(r.material.normal, r.v))) * gi.baseSpecularOn;
        RayLight ofRay = rayLightAt(frame, r.position, r.geometric, specular / diffuse, radiance, random);
        // One ray of 4x4 pixels counts, however many there are.
        if (all((pixel / frame.giBlock) % (4 / frame.giBlock) == 0))
        {
            countRayLight(frame, ofRay, random);
        }
        light.light = boundedRayLight(frame, ofRay, light.light, tint);
    }
    light.way = packOctahedral(reflect(ray.pdf > 0.0 ? ray.direction : r.geometric, r.mirror));
    light.pixel = pixel.x | (pixel.y << 16);
    light.distance = ray.pdf > 0.0 && ray.hit ? length(ray.position - r.position) : kSkyDistance;
    return kTier;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void giQuickMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    uint2 blocks = lightBlocks(frame);
    if (any(id.xy >= blocks))
    {
        return;
    }
    BlockLight light = {};
    light.pixel = kNoBlockLight;
    uint2 pixel;
    if ((frame.flags & kFrameIndirectLighting) != 0 && pickPixel(frame, gParams.signals, id.xy, kRandomGiPixel, pixel))
    {
        Tier tier = lightBlock<Tier.Quick>(frame, pixel, light);
        if (tier != Tier.Quick)
        {
            enqueue(gParams.queue, tier, pixel);
        }
    }
    gParams.blockLights[id.y * blocks.x + id.x] = light;
}

void lightQueued<let kTier : Tier>(uint thread)
{
    FrameConstants* frame = gParams.frame;
    uint2 pixel;
    if (dequeue(gParams.queue, kTier, thread, pixel))
    {
        BlockLight light;
        lightBlock<kTier>(frame, pixel, light);
        uint2 block = pixel / frame.giBlock;
        gParams.blockLights[block.y * lightBlocks(frame).x + block.x] = light;
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void giShadeMain(uint3 id : SV_DispatchThreadID)
{
    lightQueued<Tier.Shade>(id.x);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void giTraceMain(uint3 id : SV_DispatchThreadID)
{
    lightQueued<Tier.Full>(id.x);
}
