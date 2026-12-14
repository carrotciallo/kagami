// SPDX-License-Identifier: Apache-2.0
// Secondary path vertices of the real-time indirect passes (docs/rendering.md §5): the closest hit
// of a ray, the light it sends back along the ray, and what a miss returns. A hit sends back one
// NEE sample and the radiance cache for its diffuse lobe; a cache miss continues the indirect path
// (up to 64 vertices, with the reference path tracer's Russian roulette from vertex 3) until a
// cached cell or the environment. For its specular lobe, chosen in proportion to the lobes'
// albedos, one reflection ray reaches the next hit (bounce 2, §5.1): the cache stores no
// view-dependent light. ReSTIR DI owns every emitter it samples (§4.1), so with direct lighting on
// a hit adds no emission and a miss adds only the uniform environment, which DI does not sample.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/atmosphere.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/lighting.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/radiance_cache.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/trace.slang";

// §5.3: the specular lobe of rougher pixels comes from the GI sample; smoother ones trace their own.
// Rough hits on secondary paths likewise take their specular light from the cache.
static const float kSpecTraceMaxRoughness = 0.3;
// Below this diffuse albedo the cache says too little about the light a surface receives.
static const float kMinCacheDiffuse = 0.02;

struct PathVertex
{
    float3 position;  // Camera-relative.
    float3 geometric; // Geometric normal on the side the ray arrived from.
    float3 v;         // Towards the ray origin.
    float distance;   // From the ray origin.
    MaterialSample material;
    BsdfLobes lobes;
    bool cacheable; // The ray arrived on a side the cache stores: a front face or a double-sided one.
    bool lightProxy;
    bool frontFace; // The ray arrived on the outward side (Surface::frontFace).
    uint instance;  // traceVertex hits only.
};

// Closest hit along the ray among the TLAS instances in `mask`, cut-out texels skipped; false on
// a miss. `lod` is the texture mip level at the hit.
bool traceVertex(FrameConstants* frame, float3 origin, float3 direction, float lod, uint mask, out PathVertex x)
{
    x = (PathVertex)0;
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = 1e30;
    TraceHit hit;
    if (!traceClosest(frame, ray, mask, lod, hit))
    {
        return false;
    }
    float2 b = hit.barycentrics;
    MeshRecord mesh = frame.meshes[frame.instances[hit.instance].mesh];
    uint3 indices = primitiveIndices(mesh, hit.primitive);
    Surface s = interpolateSurface(frame, hit.instance, indices, float3(1.0 - b.x - b.y, b.x, b.y), direction);
    x.position = s.position;
    x.geometric = s.geometricNormal;
    x.v = -direction;
    x.distance = hit.distance;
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
    return true;
}

bool directLightingOn(FrameConstants* frame)
{
    return (frame.flags & kFrameDirectLighting) != 0;
}

// Radiance a ray that left the scene in `direction` collects past its first bounce.
float3 missRadiance(FrameConstants* frame, float3 direction)
{
    return directLightingOn(frame) && frame.skyProbability > 0.0 ? float3(0.0) : environmentRadiance(frame, direction);
}

// The indirect diffuse radiance x reflects, from the radiance cache.
float3 cachedIndirect(FrameConstants* frame, PathVertex x)
{
    float3 radiance;
    if (x.cacheable && cacheLookup(frame, x.position, x.geometric, radiance))
    {
        return radiance;
    }
    // Unknown: a back face or a cell no training path has reached. The environment is no estimate
    // for it (indoors it is occluded), so the path ends dark until the cache learns the cell.
    return float3(0.0);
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
    for (uint i = 0; i < frame.lightCount; ++i)
    {
        LightHit hit;
        if (intersectLight(frame.lights[i], origin, direction, hit) &&
            (!found || hit.distance <= x.distance * 1.001 + 1e-4))
        {
            float w = bsdfPdf > 0.0 ? powerHeuristic(bsdfPdf, lightSelectionPdf(frame, i) * hit.pdf) : 1.0;
            radiance += hit.radiance * w;
        }
    }
    if (!found)
    {
        float skyPdf = bsdfPdf > 0.0 ? skyHitPdf(frame, direction) : 0.0;
        float w = skyPdf > 0.0 ? powerHeuristic(bsdfPdf, skyPdf) : 1.0;
        return radiance + environmentRadiance(frame, direction) * w;
    }
    // Light proxies are the visible surfaces of the analytic lights intersected above.
    return x.cacheable && !x.lightProxy ? radiance + x.material.emission : radiance;
}

// Direct light x sends back along the ray: one NEE sample, or, with direct lighting off, its own
// emission.
float3 vertexDirect(FrameConstants* frame, PathVertex x, inout Random random)
{
    if (!directLightingOn(frame))
    {
        return x.lightProxy ? float3(0.0) : x.material.emission;
    }
    return sampleDirect(frame, x.position, x.geometric, x.material.normal, x.v, x.lobes, random);
}

// Interfaces the refracted path crosses (§9.2). From kRefractionRouletteInterface on, Russian
// roulette on the throughput ends absorbed paths early. A path still going after the last one takes
// a terminal ray that skips transmissive instances, which keeps the light rough interfaces trap by
// internal reflection (a 4-interface cap lost 7 % of it at roughness 0.5) at the cost of the
// remaining bends, Fresnel and absorption.
static const uint kMaxRefractionInterfaces = 8;
static const uint kRefractionRouletteInterface = 2;

// Between opaque vertices, NEE owns sampled emitters with weight one. After refraction or
// delta reflection even interface NEE stops (§9.5). A miss still sees the unsampled uniform
// environment. Return interface light separately from the weight of the next opaque vertex.
bool followInterfaces(FrameConstants* frame, float lod, inout Random random, inout PathVertex x,
                      out float3 light, out float3 throughput)
{
    light = float3(0.0);
    throughput = float3(1.0);
    bool caustic = false;
    [loop]
    for (uint i = 0; i < kMaxRefractionInterfaces && x.lobes.dielectric > 0.0; ++i)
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
            light += throughput * sampleDirect(frame, x.position, x.geometric, x.material.normal, x.v,
                                               lobes, random, true);
        }
        BsdfSample bs = sampleBsdf(frame.bsdfLuts, x.material, x.v, float3(random.next(), random.next2()), inside);
        if (bs.pdf <= 0.0 || all(bs.weight <= 0.0))
        {
            return false;
        }
        caustic = caustic || bs.transmitted || bs.delta;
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
        float3 direction = bs.transmitted && !volume ? -x.v : bs.direction;
        float3 side = bs.transmitted || bs.diffuseTransmitted ? -x.geometric : x.geometric;
        float below = dot(direction, side);
        if (below <= 0.0)
        {
            direction = normalize(direction - 2.0 * below * side + 1e-4 * side);
        }
        float3 origin = offsetRayOrigin(x.position, side);
        uint mask = i + 1 == kMaxRefractionInterfaces ? kRayMaskAll & ~kTlasMaskTransmissive : kRayMaskAll;
        if (!traceVertex(frame, origin, direction, lod, mask, x))
        {
            light += throughput * missRadiance(frame, direction);
            return false;
        }
    }
    return true;
}

// A cosine-distributed direction around shading normal `n`. Shading normals of tessellated
// surfaces send some samples below the geometric surface; those are mirrored across it instead of
// dropped, which would darken curved surfaces.
float3 sampleDiffuseDirection(float3 n, float3 geometric, float2 u)
{
    float3 direction = sampleCosineHemisphere(n, u);
    float below = dot(direction, geometric);
    if (below <= 0.0)
    {
        direction = normalize(direction - 2.0 * below * geometric + 1e-4 * geometric);
    }
    return direction;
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
// proportion to its albedo: direction `l` and weight f_spec * cos / pdf over the mixture. The pick
// draws a number only when several lobes are on, so materials without layers keep their random
// sequence. False when the sample leaves the surface. Near-mirror lobes are widened to alpha 2e-3,
// where the pdf is still finite.
bool sampleSpecularLobe(BsdfLobes lobes, float3 n, float3 geometric, float3 v, inout Random random, out float3 l,
                        out float3 weight)
{
    l = n;
    weight = float3(0.0);
    float2 u = random.next2();
    float nv = dot(n, v);
    if (nv <= kBsdfMinCos)
    {
        return false;
    }
    BsdfLobes b = lobes;
    b.alpha = max(b.alpha, 2e-3);
    b.alphaT = max(b.alphaT, 2e-3);
    b.alphaB = max(b.alphaB, 2e-3);
    b.coatAlpha = max(b.coatAlpha, 2e-3);
    float wBase = b.baseSpecularOn * luminance(baseSpecularAlbedo(b, nv));
    float wCoat = b.coat > 0.0 ? b.coatOn * coatAlbedo(b) : 0.0;
    float wSheen = b.sheenOn * luminance(sheenAlbedo(b, nv));
    float total = wBase + wCoat + wSheen;
    if (!(total > 0.0))
    {
        return false;
    }
    float pBase = wBase / total;
    float pCoat = wCoat / total;
    float pSheen = wSheen / total;
    float pick = pBase < 1.0 ? random.next() : 1.0;
    if (pick < pCoat)
    {
        l = sampleCoatDirection(b, v, u);
    }
    else if (pick < pCoat + pSheen)
    {
        l = sampleCosineHemisphere(n, u);
    }
    else
    {
        l = reflect(-v, sampleBaseNormal(b, n, v, u));
    }
    float nl = dot(l, n);
    if (dot(l, geometric) <= 0.0 || nl <= kBsdfMinCos)
    {
        return false;
    }
    float pdf = pBase * baseReflectionPdf(b, n, v, l) + pCoat * coatReflectionPdf(b, v, l) + pSheen * nl / kPi;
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
};

// On a cache miss, continue the indirect path instead of stopping at the next vertex: one NEE
// sample per hit and a stochastic BSDF sample to the next, with the reference path tracer's
// Russian roulette, until the path reaches a cached cell or ends. A cached rough dielectric
// estimates both lobes from its diffuse radiance. On a miss use the same approximation with a
// fresh cosine sample. Smooth surfaces pick one lobe by albedo. A path whose footprint at x is
// narrower than the cache cells (§5.1) passes the radius `lookupJitter` (meters, 0 otherwise) for
// its first vertex: the lookup moves by a uniform offset in x's tangent disk of that radius, so the
// error of one cell spreads over noise instead of showing its shape.
// This step handles current vertex x: false ends the path, with path.radiance final; true leaves
// the next segment's `direction`, out of the back of x when `behind`.
bool continueIndirect(FrameConstants* frame, PathVertex x, float lookupJitter, inout IndirectPath path,
                      inout Random random, out float3 direction, out bool behind)
{
    direction = x.material.normal;
    behind = false;
    float3 radiance = float3(0.0);
    bool missing = false;
    if (x.cacheable)
    {
        float3 p = x.position;
        if (lookupJitter > 0.0)
        {
            float3 t;
            float3 b;
            basis(x.geometric, t, b);
            float2 u = random.next2();
            float r = lookupJitter * sqrt(u.x);
            float phi = 2.0 * kPi * u.y;
            p += r * (cos(phi) * t + sin(phi) * b);
        }
        missing = !cacheLookup(frame, p, x.geometric, radiance);
    }
    float3 specular = specularAlbedo(x.lobes, dot(x.material.normal, x.v));
    float3 diffuse = layeredDiffuse(x.lobes) + layeredTransmission(x.lobes);
    bool smoothCoat = x.lobes.coat > 0.0 && x.lobes.coatRoughness < kSpecTraceMaxRoughness;
    bool rough = baseRoughness(x.lobes) >= kSpecTraceMaxRoughness && !smoothCoat &&
                 all(diffuse > kMinCacheDiffuse);
    if (rough && !missing)
    {
        path.radiance += path.throughput * radiance * (1.0 + specular / diffuse);
        return false;
    }
    float share = rough ? 0.0 : specularShare(specular, x.lobes);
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
        weight *= rough ? 1.0 + specular / diffuse : float3(1.0 / (1.0 - share));
    }
    else
    {
        // The cached diffuse light of x counts on both lobes, as before the continuation.
        path.radiance += path.throughput * radiance;
        if (!sampleSpecularLobe(x.lobes, x.material.normal, x.geometric, x.v, random, direction, weight))
        {
            return false;
        }
        weight /= share;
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
        if (y.cacheable && cacheLookup(frame, y.position, y.geometric, cached))
        {
            path.radiance += path.throughput * cached;
        }
        return false;
    }
    path.vertex++;
    return path.vertex <= kMaxIndirectBounces;
}

// The indirect light first secondary hit x sends back: its cached cell, or on a miss the
// continuation (continueIndirect).
float3 vertexIndirect(FrameConstants* frame, PathVertex x, float lod, float lookupJitter, inout Random random)
{
    IndirectPath path = { float3(0.0), float3(1.0), 1 };
    float3 direction;
    bool behind;
    [loop]
    while (continueIndirect(frame, x, lookupJitter, path, random, direction, behind))
    {
        float3 origin = offsetRayOrigin(x.position, behind ? -x.geometric : x.geometric);
        if (!traceVertex(frame, origin, direction, lod, kRayMaskAll, x))
        {
            return path.radiance + path.throughput * missRadiance(frame, direction);
        }
        if (!gatherIndirect(frame, x, vertexDirect(frame, x, random), path))
        {
            break;
        }
        lookupJitter = 0.0;
    }
    return path.radiance;
}
