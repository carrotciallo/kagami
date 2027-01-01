// SPDX-License-Identifier: Apache-2.0
// Secondary path vertices of the real-time indirect passes (docs/rendering.md §5): the closest hit
// of a ray, the light it sends back along the ray, and what a miss returns. A hit sends back one
// NEE sample and the radiance cache for its diffuse lobe; a cache miss continues the indirect path
// (up to 64 vertices, with the reference path tracer's Russian roulette from vertex 3) until a
// cached cell or the environment. For its specular lobe, chosen in proportion to the lobes'
// albedos, one reflection ray reaches the next hit (bounce 2, §5.1): the cache stores no
// view-dependent light. direct_light owns every emitter it samples (§4.1), so with direct lighting on
// a hit adds no emission and a miss adds only the uniform environment, which DI does not sample.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/environment.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/light_mix.slang";
import "common/lighting.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/mirror_lights.slang";
import "common/radiance_cache.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/trace.slang";

// Below this diffuse albedo the cache says too little about the light a surface receives.
static const float kMinCacheDiffuse = 0.02;
static const float kSkipLookup = -1.0; // continueIndirect's lookupJitter.

struct PathVertex
{
    float3 position;  // Camera-relative.
    float3 geometric; // Geometric normal on the side the ray arrived from.
    float3 v;         // Towards the ray origin.
    float distance;   // From the ray origin.
    float vertexScale; // Surface::vertexScale; 0 at a G-buffer position (offsetRayOrigin).
    MaterialSample material;
    BsdfLobes lobes;
    bool cacheable; // The ray arrived on a side the cache stores: a front face or a double-sided one.
    bool lightProxy;
    bool frontFace; // The ray arrived on the outward side (Surface::frontFace).
    uint instance;  // traceVertex hits only.
    uint primitive; // traceVertex hits only.
    EmitterMix mix; // Of its last NEE sample (vertexDirect).
    // A flat mirror whose reflections of the directional lights the NEE of the vertex before samples
    // (common/mirror_lights.slang). Rays from vertices without NEE clear it.
    bool mirrorSide;
};

// The vertex at `hit` of a ray along `direction`; `lod` is the texture mip level there.
PathVertex vertexAt(FrameConstants* frame, TraceHit hit, float3 direction, float lod)
{
    PathVertex x = {};
    float2 b = hit.barycentrics;
    InstanceRecord record = frame.instances[hit.instance];
    MeshRecord mesh = frame.meshes[record.mesh];
    uint3 indices = primitiveIndices(mesh, record.blasLod, hit.primitive);
    Surface s = interpolateSurface(frame, hit.instance, indices, float3(1.0 - b.x - b.y, b.x, b.y), direction);
    x.position = s.position;
    x.geometric = s.geometricNormal;
    x.v = -direction;
    x.distance = hit.distance;
    x.vertexScale = s.vertexScale;
    x.material = evaluateMaterial(frame, s, lod);
    if (dot(x.material.normal, x.v) <= kBsdfMinCos)
    {
        // Interpolated normals turn away from grazing rays at silhouettes; shade with the facet.
        x.material.normal = s.geometricNormal;
    }
    x.lobes = decompose(frame.bsdfLuts, x.material, x.v, false);
    x.cacheable = s.frontFace || (frame.materials[s.material].flags & kMaterialDoubleSided) != 0;
    x.lightProxy = (s.flags & kInstanceLightProxy) != 0;
    x.frontFace = s.frontFace;
    x.instance = hit.instance;
    x.primitive = hit.primitive;
    x.mirrorSide = isMirrorSide(frame, hit.instance, s.geometricNormal);
    return x;
}

// Whether the material of x has more to it than a kernel without extended materials knows.
bool lacksMaterial(FrameConstants* frame, PathVertex x)
{
    return !kExtendedMaterials &&
           (frame.materials[frame.instances[x.instance].material].flags & kMaterialExtension) != 0;
}

RayDesc rayFrom(float3 origin, float3 direction)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = 1e30;
    return ray;
}

// Closest hit along the ray among the TLAS instances in `mask`, cut-out texels skipped; false on a miss.
bool traceVertex(FrameConstants* frame, float3 origin, float3 direction, float lod, uint mask, out PathVertex x)
{
    x = (PathVertex)0;
    TraceHit hit;
    if (!traceClosest(frame, rayFrom(origin, direction), mask, lod, hit))
    {
        return false;
    }
    x = vertexAt(frame, hit, direction, lod);
    return true;
}

bool directLightingOn(FrameConstants* frame)
{
    return (frame.flags & kFrameDirectLighting) != 0;
}

// Radiance a ray that left the scene in `direction` collects past its first bounce: what no light
// sampling at its origin covers: below the horizon of the atmosphere, that is the planet's ground.
float3 missRadiance(FrameConstants* frame, float3 direction)
{
    bool sampled = directLightingOn(frame) && skySampled(frame, direction);
    return sampled ? float3(0.0) : environmentRadiance(frame, direction);
}

// Light along a mirror (or refracted) segment: area lights in front of the hit, the emission of
// the surface hit, or on a miss the environment with its sun disks. `bsdfPdf` is the solid-angle
// pdf of `direction` when NEE at `origin` sampled the lights and the sky too: those then take the
// power heuristic (§4.1). 0 when no NEE did (weight 1); emissive surfaces always take weight 1,
// as that NEE leaves them out.
float3 mirrorEmission(FrameConstants* frame, float3 origin, float3 direction, bool found, PathVertex x,
                      float bsdfPdf)
{
    if (!directLightingOn(frame))
    {
        return found ? float3(0.0) : environmentRadiance(frame, direction); // vertexDirect has the emission.
    }
    float3 radiance = float3(0.0);
    for (uint j = 0; j < frame.rayLightCount; ++j)
    {
        uint i = frame.rayLights[j];
        LightHit hit;
        if (intersectLight(frame.lights[i], origin, direction, hit) &&
            (!found || hit.distance <= x.distance * 1.001 + 1e-4))
        {
            float lightPdf = lightSelectionPdf(frame, frameMix(frame), origin, i) * hit.pdf;
            float w = bsdfPdf > 0.0 ? powerHeuristic(bsdfPdf, lightPdf) : 1.0;
            radiance += hit.radiance * w;
        }
    }
    if (!found)
    {
        float skyPdf = bsdfPdf > 0.0 ? skyHitPdf(frame, frame.skyProbability, direction) : 0.0;
        float w = skyPdf > 0.0 ? powerHeuristic(bsdfPdf, skyPdf) : 1.0;
        return radiance + environmentRadiance(frame, direction) * w;
    }
    // Light proxies are the visible surfaces of the analytic lights intersected above.
    return x.cacheable && !x.lightProxy ? radiance + x.material.emission : radiance;
}

// What a smooth surface mirrors of the lamps and the sky alone: a ray that evaluates no other material.
float3 mirroredLamps(FrameConstants* frame, float3 origin, float3 direction)
{
    TraceHit hit;
    bool found = traceClosest(frame, rayFrom(origin, direction), kRayMaskAll, 0.0, hit);
    PathVertex x = {};
    x.distance = hit.distance;
    if (found && any(frame.materials[frame.instances[hit.instance].material].emissive > 0.0))
    {
        x = vertexAt(frame, hit, direction, 0.0);
    }
    return mirrorEmission(frame, origin, direction, found, x, 0.0);
}

// The least GGX alpha (`lightAlpha` of vertexDirect) with which surfaces that light a rough one reflect the lights.
// The image of a sun or a lamp in a smooth surface is a thousand times brighter than the surface, and the few rays
// that find it showed as blots. Spreading the image over more rays keeps its light.
static const float kIndirectLightAlpha = 0.25;

// Direct light x sends back along the ray: one NEE sample of each directional light and of each that a mirror
// reflects here, and one of the sky or a finite emitter; or, with direct lighting off, its own
// emission. Where the path goes on from x with a specular ray of probability `specularShare` that
// collects the emitters it reaches (reflectedEmitters), NEE shares those with it by MIS (§4.1).
float3 vertexDirect(FrameConstants* frame, inout PathVertex x, inout Random random, float specularShare = 0.0,
                    float lightAlpha = 0.0)
{
    if (!directLightingOn(frame))
    {
        return x.lightProxy ? float3(0.0) : x.material.emission;
    }
    uint cell = mixCell(frame, x.position, x.geometric);
    x.mix = learnedMix(frame, cell);
    uint images = x.mirrorSide ? 0 : mirrorLightsAt(frame, x.position);
    uint suns = x.mirrorSide ? 0 : frame.directionalCount + countbits(images);
    bool others = x.mix.sky + x.mix.finite > 0.0;
    float3 light = float3(0.0);
    // One loop, as each shadow ray query of the source is a traversal of its own on the GPU.
    [loop]
    for (uint i = others ? 0 : 1; i <= suns; ++i)
    {
        uint directional = i == 0 ? kDrawEmitter : i - 1;
        if (i > frame.directionalCount)
        {
            directional = frame.directionalCount + firstbitlow(images);
            images &= images - 1;
        }
        light += sampleDirect(frame, x.mix, i == 0 ? cell : kNoMixCell, x.position, x.vertexScale, x.geometric,
                              x.material.normal, x.v, x.lobes, random, false, specularShare, x.mirrorSide, directional,
                              lightAlpha);
    }
    return light;
}

// Interfaces the refracted path crosses (§9.2). From kRefractionRouletteInterface on, Russian
// roulette on the throughput ends absorbed paths early. A path still going after the last one takes
// a terminal ray that skips transmissive instances, which keeps the light rough interfaces trap by
// internal reflection (a 4-interface cap lost 7 % of it at roughness 0.5) at the cost of the
// remaining bends, Fresnel and absorption. Indirect paths take it after kMaxIndirectInterfaces.
static const uint kMaxRefractionInterfaces = 16;
static const uint kMaxIndirectInterfaces = 8;
static const uint kRefractionRouletteInterface = 2;

// Between opaque vertices, NEE owns sampled emitters with weight one. After refraction or
// delta reflection even interface NEE stops (§9.5). A miss still sees the unsampled uniform
// environment. Return interface light separately from the weight of the next opaque vertex.
// `emission`: the path came from a mirror, so that no NEE owns what it meets as long as the interfaces are smooth too
// (mirrorEmission): lamps behind a window in a mirror.
bool followInterfaces(FrameConstants* frame, float lod, inout Random random, inout PathVertex x,
                      out float3 light, out float3 throughput, bool emission = false)
{
    light = float3(0.0);
    throughput = float3(1.0);
    bool caustic = false;
    [loop]
    for (uint i = 0; i < kMaxIndirectInterfaces && x.lobes.dielectric > 0.0; ++i)
    {
        bool volume = x.material.thickness > 0.0;
        bool inside = volume && !x.frontFace;
        if (inside)
        {
            throughput *= volumeTransmittance(x.material, x.distance);
        }
        if (!directLightingOn(frame))
        {
            light += throughput * vertexDirect(frame, x, random);
        }
        else if (!caustic)
        {
            BsdfLobes lobes = inside ? decompose(frame.bsdfLuts, x.material, x.v, true) : x.lobes;
            light += throughput * sampleDirect(frame, frameMix(frame), kNoMixCell, x.position, x.vertexScale,
                                               x.geometric, x.material.normal, x.v, lobes, random, true);
        }
        BsdfSample bs = sampleBsdf(frame.bsdfLuts, x.material, x.v, float3(random.next(), random.next2()), inside);
        if (bs.pdf <= 0.0 || all(bs.weight <= 0.0))
        {
            return false;
        }
        caustic = caustic || bs.transmitted || bs.delta;
        emission = emission && bs.delta;
        throughput *= bs.weight;
        if (i >= kRefractionRouletteInterface)
        {
            float survive = saturate(max(throughput.x, max(throughput.y, throughput.z)));
            if (random.next() >= survive)
            {
                return false;
            }
            throughput /= survive;
        }
        float3 side = bs.transmitted || bs.diffuseTransmitted ? -x.geometric : x.geometric;
        float3 direction = mirrorAbove(bs.transmitted && !volume ? -x.v : bs.direction, side);
        float3 origin = offsetRayOrigin(x.position, side, x.vertexScale);
        uint mask = i + 1 == kMaxIndirectInterfaces ? kRayMaskAll & ~kTlasMaskTransmissive : kRayMaskAll;
        bool found = traceVertex(frame, origin, direction, lod, mask, x);
        light += throughput * (emission ? mirrorEmission(frame, origin, direction, found, x, 0.0)
                               : found  ? float3(0.0)
                                        : missRadiance(frame, direction));
        if (!found)
        {
            return false;
        }
    }
    return true;
}

// A cosine-distributed direction around shading normal `n`, above the facet.
float3 sampleDiffuseDirection(float3 n, float3 geometric, float2 u)
{
    return mirrorAbove(sampleCosineHemisphere(n, u), geometric);
}

// The diffuse reflection albedo under the coat and sheen, seen from the viewer.
float3 layeredDiffuse(BsdfLobes lobes)
{
    return lobes.diffuse * (lobes.coatAttenuation * lobes.sheenView);
}

// The thin-walled diffuse transmission albedo under the coat and sheen (§3.1).
float3 layeredTransmission(BsdfLobes lobes)
{
    return lobes.diffuseTransmission * (lobes.coatAttenuation * lobes.sheenView);
}

// Probability that a diffuse ray leaves through the back, in proportion to the diffuse
// transmission the surface carries (§3.1).
float diffuseTransmissionShare(BsdfLobes b)
{
    float back = luminance(b.diffuseTransmission);
    float front = luminance(b.diffuse);
    return back > 0.0 ? back / (back + front) : 0.0;
}

// Probability of following the specular lobes rather than the diffuse ones (reflection and
// transmission): their share of the albedo.
float specularShare(float3 specularAlbedo, BsdfLobes lobes)
{
    float specular = luminance(specularAlbedo);
    float diffuse = luminance(layeredDiffuse(lobes) + layeredTransmission(lobes));
    return specular + diffuse > 0.0 ? specular / (specular + diffuse) : 0.0;
}

// One sample of the specular lobes of `lobes` switched on (base GGX, coat, sheen), each picked in
// proportion to its albedo: direction `l`, its solid-angle `pdf` over the mixture and weight
// f_spec * cos / pdf. The pick draws a number only when several lobes are on, so materials without
// layers keep their random sequence. False when the sample leaves the surface. Near-mirror lobes
// are widened (widenedSpecular), where the pdf is still finite.
bool sampleSpecularLobe(BsdfLobes lobes, float3 n, float3 geometric, float3 v, inout Random random, out float3 l,
                        out float3 weight, out float pdf)
{
    l = n;
    weight = float3(0.0);
    pdf = 0.0;
    float2 u = random.next2();
    float nv = dot(n, v);
    if (nv <= kBsdfMinCos)
    {
        return false;
    }
    BsdfLobes b = widenedSpecular(lobes);
    float3 picks = specularLobePicks(b, nv);
    if (all(picks <= 0.0))
    {
        return false;
    }
    float pick = picks.x < 1.0 ? random.next() : 1.0;
    if (pick < picks.y)
    {
        l = sampleCoatDirection(b, v, u);
    }
    else if (pick < picks.y + picks.z)
    {
        l = sampleCosineHemisphere(n, u);
    }
    else
    {
        l = reflect(-v, sampleBaseNormal(b, n, v, u));
    }
    if (dot(l, geometric) <= 0.0 || dot(l, n) <= kBsdfMinCos)
    {
        return false;
    }
    pdf = specularLobePdf(b, picks, n, v, l);
    if (!(pdf > 0.0))
    {
        return false;
    }
    weight = evaluateLobes(b, n, v, l).specular / pdf;
    return all(isfinite(weight));
}

// Russian roulette for the miss continuation, matching reference_pt's rule and vertex numbering:
// the G-buffer surface is vertex 0, the first secondary hit vertex 1, and the path is certain
// through vertex 2. The continuation samples no vertex past kMaxIndirectBounces, a safety cap.
static const uint kMaxIndirectBounces = 64;
static const uint kIndirectRouletteBounce = 3;

bool surviveIndirect(uint vertex, inout Random random, inout float3 throughput)
{
    if (vertex < kIndirectRouletteBounce)
    {
        return true;
    }
    float survive = saturate(max(throughput.x, max(throughput.y, throughput.z)));
    if (random.next() >= survive)
    {
        return false;
    }
    throughput /= survive;
    return true;
}

// An indirect path past its caller's fixed vertices, which continueIndirect and gatherIndirect
// extend one vertex at a time. The caller traces each segment: every call site of traceVertex and
// vertexDirect is a ray query object of its own (tests/renderer/shader_ray_query_test.cpp), so
// cache_update shares its one call site between training and continuation.
struct IndirectPath
{
    float3 radiance;   // Gathered so far.
    float3 throughput; // From the start of the continuation to the current vertex.
    uint vertex;       // Number of the current vertex (surviveIndirect).
    bool missed;       // The start found no cell in the cache: the path estimates it.
    float3 cellShare;  // Of `radiance`: what the start's cell would hold (cacheDeposit).
};

// What a rough surface sends back whose diffuse light is `light`: its specular lobes get the same light from around.
// Varnished wood has next to no blue of its own, so their light comes from the luminance, not from each channel.
float3 withSpecular(float3 light, float3 specular, float3 diffuse)
{
    return light + specular * (luminance(light) / luminance(diffuse));
}

// Whether x's specular light comes from its cache cell instead of a continuation ray: no lobe is
// smooth enough for spec_trace and the diffuse albedo carries the cell's light.
bool cacheHoldsSpecular(BsdfLobes lobes, float3 diffuse)
{
    bool smoothCoat = lobes.coat > 0.0 && lobes.coatRoughness < kSpecTraceMaxRoughness;
    return baseRoughness(lobes) >= kSpecTraceMaxRoughness && !smoothCoat && luminance(diffuse) > kMinCacheDiffuse;
}

// The most that continueIndirect samples the specular lobes, in proportion to their albedo: of its share alone,
// every second path went on from a dark varnish that reflects 4 %, to little effect where the cache knows the rest.
static const float kSpecularContinuation = 2.0;

// The probability that continueIndirect at x samples its specular lobes.
float continuationSpecularShare(PathVertex x)
{
    float3 diffuse = layeredDiffuse(x.lobes) + layeredTransmission(x.lobes);
    if (cacheHoldsSpecular(x.lobes, diffuse))
    {
        return 0.0;
    }
    float3 specular = specularAlbedo(x.lobes, dot(x.material.normal, x.v));
    float share = specularShare(specular, x.lobes);
    return any(diffuse > 0.0) ? min(share, kSpecularContinuation * luminance(specular)) : share;
}

// `p` moved by a uniform offset of up to `radius` metres in the plane of `normal`.
float3 jitteredLookup(float3 p, float3 normal, float radius, inout Random random)
{
    float3 t;
    float3 b;
    basis(normal, t, b);
    float2 u = random.next2();
    float r = radius * sqrt(u.x);
    float phi = 2.0 * kPi * u.y;
    return p + r * (cos(phi) * t + sin(phi) * b);
}

// All the light that x sends back, as a rough surface would, from the cells around `p` alone: one sample of hundreds of
// lamps is most of the noise of an indirect ray, and most of its cost. False where they know too little.
bool cachedLight(FrameConstants* frame, PathVertex x, float3 p, out float3 light)
{
    light = float3(0.0);
    float3 diffuse = layeredDiffuse(x.lobes) + layeredTransmission(x.lobes);
    if (!directLightingOn(frame) || !x.cacheable || x.lobes.dielectric > 0.0 || luminance(diffuse) <= kMinCacheDiffuse)
    {
        return false;
    }
    uint axis = normalAxis(x.geometric);
    float3 direct;
    float3 indirect;
    if (cacheSamples(frame, p, axis + kCacheDirectAxis, direct) < kCacheYoungSamples ||
        cacheSamples(frame, p, axis, indirect) == 0)
    {
        return false;
    }
    light = withSpecular(direct + indirect, specularAlbedo(x.lobes, dot(x.material.normal, x.v)), diffuse);
    return true;
}

static const float kGlintCells = 4.0;

// The light that smooth glass at `position` of normal `n` sends back towards a mirror which shows it, per share
// reflected: the lamps, and what the cache knows of the surface. `direction` leads to the glass.
float3 reflectedByGlass(FrameConstants* frame, float3 position, float3 n, float3 direction, float scale, float lod,
                        inout Random random)
{
    float3 facing = dot(n, direction) < 0.0 ? n : -n;
    float3 origin = offsetRayOrigin(position, facing, scale);
    float3 back = reflect(direction, facing);
    PathVertex x;
    bool found = traceVertex(frame, origin, back, lod, kRayMaskAll & ~kTlasMaskTransmissive, x);
    float3 light = mirrorEmission(frame, origin, back, found, x, 0.0);
    if (found)
    {
        // No texture that is worth keeping, but the cells would show.
        float around = kGlintCells * kCacheCellSize * exp2(float(cacheBaseLevel(frame, x.position)));
        float3 cached;
        cachedLight(frame, x, jitteredLookup(x.position, x.geometric, around, random), cached);
        light += cached;
    }
    return light;
}

// Teaches the cells at x the direct light that it sends back, `direct`.
void trainDirect(FrameConstants* frame, CacheStaging* staging, PathVertex x, float3 direct)
{
    float3 diffuse = layeredDiffuse(x.lobes) + layeredTransmission(x.lobes);
    if (directLightingOn(frame) && x.cacheable && luminance(diffuse) > kMinCacheDiffuse)
    {
        float3 specular = specularAlbedo(x.lobes, dot(x.material.normal, x.v));
        cacheDepositOnAxis(frame, staging, frame.exposure, x.position, normalAxis(x.geometric) + kCacheDirectAxis,
                           direct * diffuse / max(diffuse + specular, 1e-6));
    }
}

// The light from other surfaces alone that x sends back, from the cell at `p`, as if it were rough: what a reflection
// shows of reflections. False where x has no light of its own in the cache.
bool cachedIndirect(FrameConstants* frame, PathVertex x, float3 p, out float3 light)
{
    float3 diffuse = layeredDiffuse(x.lobes) + layeredTransmission(x.lobes);
    light = float3(0.0);
    if (!x.cacheable || luminance(diffuse) <= kMinCacheDiffuse || !cacheLookup(frame, p, x.geometric, light))
    {
        return false;
    }
    light = withSpecular(light, specularAlbedo(x.lobes, dot(x.material.normal, x.v)), diffuse);
    return true;
}

// On a cache miss, continue the indirect path instead of stopping at the next vertex: one NEE
// sample per hit and a stochastic BSDF sample to the next, with the reference path tracer's
// Russian roulette, until the path reaches a cached cell or ends. A cached rough dielectric
// estimates both lobes from its diffuse radiance. On a miss use the same approximation with a
// fresh cosine sample. Smooth surfaces pick one lobe by albedo. A path whose footprint at x is
// narrower than the cache cells (§5.1) passes the radius `lookupJitter` (meters, 0 otherwise) for
// its first vertex: the lookup moves by a uniform offset in x's tangent disk of that radius, so the
// error of one cell spreads over noise instead of showing its shape. kSkipLookup continues the path
// from its first vertex as on a miss.
// This step handles current vertex x: false ends the path, with path.radiance final; true leaves
// the next segment's `direction`, out of the back of x when `behind`.
bool continueIndirect(FrameConstants* frame, PathVertex x, float lookupJitter, inout IndirectPath path,
                      inout Random random, out float3 direction, out bool behind, out float specularPdf)
{
    direction = x.material.normal;
    behind = false;
    specularPdf = 0.0;
    float3 radiance = float3(0.0);
    bool missing = false;
    if (x.cacheable)
    {
        float3 p = lookupJitter > 0.0 ? jitteredLookup(x.position, x.geometric, lookupJitter, random) : x.position;
        missing = lookupJitter == kSkipLookup || !cacheLookup(frame, p, x.geometric, radiance);
    }
    if (path.vertex == 1)
    {
        path.missed = missing;
    }
    float3 specular = specularAlbedo(x.lobes, dot(x.material.normal, x.v));
    float3 diffuse = layeredDiffuse(x.lobes) + layeredTransmission(x.lobes);
    // A cell holds the light of all surfaces in it: a bottle took that of its label for its own.
    radiance = any(diffuse > 0.0) ? radiance : float3(0.0);
    bool rough = cacheHoldsSpecular(x.lobes, diffuse);
    if (rough && !missing)
    {
        path.radiance += path.throughput * withSpecular(radiance, specular, diffuse);
        return false;
    }
    float share = continuationSpecularShare(x);
    float3 weight;
    if (rough || random.next() >= share)
    {
        if (!missing || !any(diffuse > 0.0))
        {
            path.radiance += path.throughput * radiance;
            return false;
        }
        float back = diffuseTransmissionShare(x.lobes);
        behind = back > 0.0 && random.next() < back;
        direction = behind ? sampleDiffuseDirection(-x.material.normal, -x.geometric, random.next2())
                           : sampleDiffuseDirection(x.material.normal, x.geometric, random.next2());
        weight = behind ? layeredTransmission(x.lobes) / back : layeredDiffuse(x.lobes) / (1.0 - back);
        weight = rough ? withSpecular(weight, specular, diffuse) : weight / (1.0 - share);
        if (path.vertex == 1)
        {
            path.cellShare = rough ? diffuse / max(diffuse + specular, 1e-6) : float3(1.0);
        }
    }
    else
    {
        // The cached diffuse light of x counts on both lobes, as before the continuation.
        path.radiance += path.throughput * radiance;
        float pdf;
        if (!sampleSpecularLobe(x.lobes, x.material.normal, x.geometric, x.v, random, direction, weight, pdf))
        {
            return false;
        }
        weight /= share;
        specularPdf = share * pdf;
    }
    path.throughput *= weight;
    return surviveIndirect(path.vertex, random, path.throughput);
}

// The continuation's next hit y, which sends back `direct` (vertexDirect). False ends the path:
// past vertex kMaxIndirectBounces, or at a dielectric, with its cached diffuse light. Interface
// transport beyond the first glass surface stays with followInterfaces (gi_trace/spec_trace/
// cache_update), not this opaque continuation.
bool gatherIndirect(FrameConstants* frame, PathVertex y, float3 direct, inout IndirectPath path)
{
    path.radiance += path.throughput * direct;
    if (y.lobes.dielectric > 0.0)
    {
        float3 cached;
        if (y.cacheable && any(y.lobes.diffuse + y.lobes.diffuseTransmission > 0.0) &&
            cacheLookup(frame, y.position, y.geometric, cached))
        {
            path.radiance += path.throughput * cached;
        }
        return false;
    }
    path.vertex++;
    return path.vertex <= kMaxIndirectBounces;
}

// The sky or the emissive triangle that a continuation ray from `from` reaches, by MIS with the NEE of
// the vertex it left, which drew from `mix`; `specularPdf` is the ray's pdf there, 0 for a diffuse ray,
// whose emitters NEE owns. `y` is the hit, if any. A sky sample almost never lands in the lobe of a
// mirror, nor does one NEE sample among many small emitters (#168): without this, mirrors on a path
// swallowed the sky (#219).
float3 reflectedEmitters(FrameConstants* frame, EmitterMix mix, float3 from, float3 direction, float specularPdf,
                         bool found, PathVertex y)
{
    if (!directLightingOn(frame) || specularPdf <= 0.0)
    {
        return found ? float3(0.0) : missRadiance(frame, direction);
    }
    if (!found)
    {
        float skyPdf = skyHitPdf(frame, mix.sky, direction);
        return environmentRadiance(frame, direction) * powerHeuristic(specularPdf, skyPdf);
    }
    if (!y.cacheable || y.lightProxy || !isEmitterInstance(frame, y.instance))
    {
        return float3(0.0);
    }
    float lightPdf = emissiveHitPdf(frame, mix.finite, y.instance, y.primitive, from, y.position);
    return y.material.emission * powerHeuristic(specularPdf, lightPdf);
}

// The indirect light first secondary hit x sends back: its cached cell, or on a miss the
// continuation (continueIndirect). With `emitters`, its specular rays collect the emitters they reach
// (reflectedEmitters); the caller then took x's own NEE with continuationSpecularShare(x). With
// `staging`, a missed cell learns what the continuation found, from the next cache_resolve on.
float3 vertexIndirect(FrameConstants* frame, PathVertex x, float lod, float lookupJitter, inout Random random,
                      bool emitters = false, CacheStaging* staging = nullptr)
{
    IndirectPath path = { float3(0.0), float3(1.0), 1, false, float3(0.0) };
    float3 start = x.position;
    float3 startNormal = x.geometric;
    float3 direction;
    bool behind;
    float specularPdf;
    [loop]
    while (continueIndirect(frame, x, lookupJitter, path, random, direction, behind, specularPdf))
    {
        float3 from = x.position;
        EmitterMix mix = x.mix;
        float3 origin = offsetRayOrigin(x.position, behind ? -x.geometric : x.geometric, x.vertexScale);
        bool found = traceVertex(frame, origin, direction, lod, kRayMaskAll, x);
        path.radiance += path.throughput *
                         reflectedEmitters(frame, mix, from, direction, emitters ? specularPdf : 0.0, found, x);
        if (!found)
        {
            break;
        }
        if (lacksMaterial(frame, x))
        {
            float3 cached;
            bool glass = frame.materialExtensions[frame.instances[x.instance].material].transmission > 0.0;
            if (!glass && x.cacheable && cacheLookup(frame, x.position, x.geometric, cached))
            {
                path.radiance += path.throughput * cached;
            }
            break;
        }
        // gatherIndirect continues from x unless it is glass or the last vertex.
        bool continues = emitters && x.lobes.dielectric <= 0.0 && path.vertex < kMaxIndirectBounces;
        float3 direct = vertexDirect(frame, x, random, continues ? continuationSpecularShare(x) : 0.0,
                                     kIndirectLightAlpha);
        if (!gatherIndirect(frame, x, direct, path))
        {
            break;
        }
        lookupJitter = 0.0;
    }
    if (staging != nullptr && path.missed)
    {
        cacheDeposit(frame, staging, frame.exposure, start, startNormal, path.radiance * path.cellShare);
    }
    return path.radiance;
}
