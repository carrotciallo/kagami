// SPDX-License-Identifier: Apache-2.0
// Indirect light (docs/rendering.md §5.2): every pixel traces one ray, cosine-distributed or, for a
// share set by a glossy base lobe's albedo, a visible-normal reflection of that lobe; the hit's
// radiance towards the pixel is one NEE sample plus vertexIndirect, with no emission (ReSTIR DI
// owns the emitters, §4.1). After a denoiser reset two dispatches of half weight run. The radiance
// cache ends the path and the denoiser accumulates it; no sample is reused across frames or
// pixels.
// The sparse entry points (§5.2.1) run the same estimator on one pixel per cell and leave the
// shading to gi_upsample.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/gbuffer.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/indirect.slang";
import "common/path.slang";
import "common/pixel_pick.slang";
import "common/radiance_cache.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/sampling.slang";
import "common/seen_light.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<GiTraceParams> gParams;
[[vk::push_constant]] ConstantBuffer<GiSparseParams> gSparse;

static const float kGiTextureLod = 2.0;
static const float kCacheMinReach = 4.0; // Shortest ray that ends in the cache, in cells.
static const uint kGlassGroupSize = 64; // gi_trace_glass threads per group (GiTraceParams::glassArgs).
// Firefly filter of mostly glossy receivers: a sample whose reflected light exceeds kFireflyRatio
// times the mean of the other glossy receivers in its subgroup, and kFireflyMinExposed in exposed
// luminance, is dropped. Diffuse receivers keep every sample: their outliers carry energy the
// denoiser spreads, and dropping them darkened narrow gaps by 6 %.
static const float kFireflyGlossyShare = 0.5;
static const float kFireflyRatio = 256.0;
static const float kFireflyMinExposed = 4.0;
// Beside a lighting grid such samples of a glossy receiver keep this much instead: dn_spread hands their light on,
// a sixth of what a rough metal reflects, but a caustic that one ray in thousands finds lay there as a blot.
static const float kGridGlossyCap = 64.0;

struct GiRay
{
    float3 direction;
    float pdf;       // Solid angle, of the mixture over both strategies; 0: no ray, no light.
    bool hit;        // False: the ray left the scene.
    float3 position; // Of the hit, camera-relative.
    float3 normal;   // Geometric normal of the hit, on the side the ray arrived from.
    float3 radiance; // From the hit, before the fog in front of it; of a miss, fog included.
    bool moving;     // The ray hit an instance that moved since the previous frame.
    bool deferred;   // Opaque kernel only: the ray hit a dielectric, gi_trace_glass follows it.
};

// The GI ray of `r`, over the lobes `gi` with a share `pGlossy` of visible-normal samples. The
// opaque kernel stops at a dielectric hit and sets `deferred`: gi_trace_glass traces the same ray
// again (same random sequence) and follows it.
GiRay traceGi<let kGlass : bool>(FrameConstants* frame, SeenLight seen, DiReceiver r, BsdfLobes gi, float pGlossy,
                                 CacheStaging* staging, inout Random random)
{
    GiRay ray = {};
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
        return ray;
    }
    ray.direction = direction;
    ray.pdf = pdf;
    PathVertex x;
    if (!traceVertex(frame, receiverOrigin(r, direction), direction, kGiTextureLod, kRayMaskAll, x))
    {
        ray.radiance = fogAlong(frame, r.position, direction, kSkyDistance, missRadiance(frame, direction),
                                random.next());
        return ray;
    }
    if (!kGlass && x.lobes.dielectric > 0.0)
    {
        ray.deferred = true;
        return ray;
    }
    ray.hit = true;
    ray.moving = movingInstance(frame, x.instance);
    // The first interface, never a vertex through it.
    ray.position = x.position;
    ray.normal = x.geometric;
    float3 throughput = float3(1.0);
    bool shade = true;
    if (kGlass && x.lobes.dielectric > 0.0)
    {
        shade = followInterfaces(frame, kGiTextureLod, random, x, ray.radiance, throughput);
    }
    float3 known;
    if (shade && seenLight(frame, seen, x, known))
    {
        ray.radiance += throughput * known;
    }
    else if (shade)
    {
        // Next to a crease many pixels' rays end in the same few cells of the adjacent wall, and one
        // bright cell showed as a bright spot there: such paths go on.
        float reach = kCacheMinReach * kCacheCellSize * float(1u << cacheBaseLevel(frame, x.position));
        float3 direct = cachedDirect(frame, staging, x, x.distance >= reach, random, continuationSpecularShare(x),
                                     kIndirectLightAlpha);
        // In fog the cells are trained by cache_update alone, whose segments carry it (§4.5).
        CacheStaging* trained = staging;
        if (fogActive(frame))
        {
            trained = nullptr;
        }
        ray.radiance += throughput * (direct + vertexIndirect(frame, x, kGiTextureLod,
                                                              x.distance < reach ? kSkipLookup : 0.0, random, true,
                                                              trained));
    }
    // Of the light a hit sends back, only the sun's image in a glossy surface exceeds the cap: at one
    // ray per pixel such caustics are fireflies.
    ray.radiance = min(ray.radiance, float3(kGiMaxRadiance));
    return ray;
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
        if ((frame.flags & kFrameLightingGrid) != 0)
        {
            float kept = min(kGridGlossyCap / max(c * frame.exposure, 1e-6), 1.0);
            v.diffuse *= kept;
            v.specular *= kept;
            return v;
        }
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

// Appends `at` (a pixel or a sparse cell) to the gi_trace_glass queue, adding a dispatch group
// for every kGlassGroupSize entries.
void enqueueGlass(uint* args, uint* queue, uint2 at)
{
    uint slot;
    InterlockedAdd(queue[0], 1u, slot);
    if (slot % kGlassGroupSize == 0)
    {
        InterlockedAdd(args[0], 1u);
    }
    queue[1 + slot] = at.x | (at.y << 16);
}

// Full rate. The opaque kernel runs on every pixel and queues those whose ray hits a dielectric;
// gi_trace_glass runs the glass kernel on the queue alone, so only they pay its registers (§5.2).
void giTrace<let kGlass : bool>(uint2 pixel)
{
    FrameConstants* frame = gParams.frame;
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, pixel));
    if (!r.valid || (frame.flags & kFrameIndirectLighting) == 0)
    {
        return;
    }
    Random random = Random(pixel, frame.frameIndex, kRandomGiTrace + (gParams.ray << 8u));
    BsdfLobes gi = indirectLobes(frame, r);
    float pGlossy = glossyShare(r, gi);
    if (pGlossy <= 0.0 && all(diffuseAlbedo(gi) + sheenAlbedo(gi, dot(r.material.normal, r.v)) <= 0.0))
    {
        return; // Smooth metal: spec_trace has all of its light.
    }
    GiRay ray = traceGi<kGlass>(frame, gParams.seen, r, gi, pGlossy, gParams.cacheStaging, random);
    if (ray.deferred)
    {
        enqueueGlass(gParams.glassArgs, gParams.glassQueue, pixel);
        return;
    }
    if (ray.moving)
    {
        markSignal(gParams.frame, gParams.signals.marks, pixel, kSignalDynamicIndirect);
    }
    BsdfValue value = reflectGi(frame, r, gi, pGlossy, ray, random);
    value.diffuse *= gParams.share;
    value.specular *= gParams.share;
    float distance = ray.hit ? length(ray.position - r.position) : kMaxHitDistance;
    addDiffuse(gParams.signals, pixel, value.diffuse, distance, frame.exposure);
    addSpecular(gParams.signals, pixel, value.specular, distance, frame.exposure);
}

// Sparse rates (§5.2.1): the same ray at one receiver per cell of `block` pixels, kept for
// gi_upsample instead of being shaded here.
void giTraceSparse<let kGlass : bool>(uint2 cell)
{
    FrameConstants* frame = gSparse.frame;
    uint index = cell.y * sparseCells(frame.extent, gSparse.block).x + cell.x;
    uint2 pixel = sparsePixel(cell, gSparse.block, gSparse.phase, frame.extent);
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gSparse.gbuffer, pixel));
    GiSample s = {};
    if (!r.valid || (frame.flags & kFrameIndirectLighting) == 0)
    {
        gSparse.samples[index] = s;
        return;
    }
    Random random = Random(pixel, frame.frameIndex, kRandomGiTrace);
    BsdfLobes gi = indirectLobes(frame, r);
    float pGlossy = glossyShare(r, gi);
    GiRay ray = traceGi<kGlass>(frame, gSparse.seen, r, gi, pGlossy, gSparse.cacheStaging, random);
    if (ray.deferred)
    {
        enqueueGlass(gSparse.glassArgs, gSparse.glassQueue, cell);
        return;
    }
    if (ray.moving)
    {
        markSignal(gSparse.frame, gSparse.signals.marks, pixel, kSignalDynamicIndirect);
    }
    BsdfValue value = reflectGi(frame, r, gi, pGlossy, ray, random);
    if (any(value.diffuse + value.specular > 0.0))
    {
        float g = ray.hit ? geometryTerm(ray.position, ray.normal, r.position) : 0.0;
        s.position = ray.hit ? ray.position : ray.direction;
        s.normal = packOctahedral(ray.normal);
        s.radiance = packGiRadiance(ray.hit ? ray.radiance : ray.radiance / ray.pdf);
        s.weight = g > 0.0 ? 1.0 / (ray.pdf * g) : 0.0;
        if (ray.hit && (s.weight <= 0.0 || isinf(s.weight)))
        {
            s = {};
        }
    }
    gSparse.samples[index] = s;
}

// Keep interface tracing out of the opaque kernel's register footprint and its SPIR-V (§3.1, §12).
// `kGlass` has to be a compile-time value: with a runtime bool the opaque module kept the
// interface loop's ray queries, and RADV reserves LDS for each one before removing dead code.
[shader("compute")]
[numthreads(8, 4, 1)]
void giTraceMain(uint3 id : SV_DispatchThreadID)
{
    if (all(id.xy < gParams.frame.extent))
    {
        giTrace<false>(id.xy);
    }
}

// For a network, the ray of one pixel of each block, whose light the pixels around share (common/pixel_pick.slang).
// So few that a queue would cost more than the registers it saves, as a pass of its own has to wait for the longest
// path of this one.
[shader("compute")]
[numthreads(8, 4, 1)]
void networkGiMain(uint3 id : SV_DispatchThreadID)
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
    if ((frame.flags & kFrameIndirectLighting) != 0 &&
        pickPixel(frame, gParams.signals, id.xy, kRandomGiPixel, pixel))
    {
        DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, pixel));
        if (r.valid)
        {
            Random random = Random(pixel, frame.frameIndex, kRandomGiTrace);
            BsdfLobes gi = indirectLobes(frame, r);
            float pGlossy = glossyShare(r, gi);
            GiRay ray = traceGi<true>(frame, gParams.seen, r, gi, pGlossy, gParams.cacheStaging, random);
            BsdfValue value = reflectGi(frame, r, gi, pGlossy, ray, random);
            bool subsurface = any(r.material.subsurfaceRadius > 0.0); // Its pass brings the diffuse light.
            light.light = (subsurface ? value.specular : value.diffuse + value.specular) /
                          pixelTint(gParams.signals, pixel);
            light.pixel = pixel.x | (pixel.y << 16);
        }
    }
    gParams.blockLights[id.y * blocks.x + id.x] = light;
}

[shader("compute")]
[numthreads(kGlassGroupSize, 1, 1)]
void giTraceGlassMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x < gParams.glassQueue[0])
    {
        uint packed = gParams.glassQueue[1 + id.x];
        giTrace<true>(uint2(packed & 0xFFFFu, packed >> 16));
    }
}

[shader("compute")]
[numthreads(8, 4, 1)]
void giTraceSparseMain(uint3 id : SV_DispatchThreadID)
{
    if (all(id.xy < sparseCells(gSparse.frame.extent, gSparse.block)))
    {
        giTraceSparse<false>(id.xy);
    }
}

[shader("compute")]
[numthreads(kGlassGroupSize, 1, 1)]
void giTraceSparseGlassMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x < gSparse.glassQueue[0])
    {
        uint packed = gSparse.glassQueue[1 + id.x];
        giTraceSparse<true>(uint2(packed & 0xFFFFu, packed >> 16));
    }
}
