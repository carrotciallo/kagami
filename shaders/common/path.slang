// SPDX-License-Identifier: Apache-2.0
// Secondary path vertices of the real-time indirect passes (docs/rendering.md §5): the closest hit
// of a ray, the light it sends back along the ray, and what a miss returns. A hit sends back one
// NEE sample, the radiance cache for its diffuse lobe, and for its specular lobe, chosen in
// proportion to the lobes' albedos, one reflection ray that ends at the next hit (bounce 2, §5.1):
// the cache stores no view-dependent light. ReSTIR DI owns every emitter it samples (§4.1), so with
// direct lighting on a hit adds no emission and a miss adds only the uniform environment, which DI
// does not sample.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/atmosphere.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/lighting.slang";
import "common/material.slang";
import "common/radiance_cache.slang";
import "common/random.slang";
import "common/sampling.slang";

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
};

// Closest opaque hit along the ray; false on a miss. `lod` is the texture mip level at the hit.
bool traceVertex(FrameConstants* frame, float3 origin, float3 direction, float lod, out PathVertex x)
{
    x = (PathVertex)0;
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = 1e30;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
    query.TraceRayInline(gAccelerationStructures[NonUniformResourceIndex(frame.tlas)], RAY_FLAG_NONE, 0xFF, ray);
    while (query.Proceed())
    {
    }
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        return false;
    }
    uint instance = query.CommittedInstanceID();
    float2 b = query.CommittedTriangleBarycentrics();
    MeshRecord mesh = frame.meshes[frame.instances[instance].mesh];
    uint3 indices = primitiveIndices(mesh, query.CommittedPrimitiveIndex());
    Surface s = interpolateSurface(frame, instance, indices, float3(1.0 - b.x - b.y, b.x, b.y), direction);
    x.position = s.position;
    x.geometric = s.geometricNormal;
    x.v = -direction;
    x.distance = query.CommittedRayT();
    x.material = evaluateMaterial(frame, s, lod);
    if (dot(x.material.normal, x.v) <= kBsdfMinCos)
    {
        // Interpolated normals turn away from grazing rays at silhouettes; shade with the facet.
        x.material.normal = s.geometricNormal;
    }
    x.lobes = decompose(frame.bsdfLuts, x.material, dot(x.material.normal, x.v), false);
    x.cacheable = s.frontFace || (frame.materials[s.material].flags & kMaterialDoubleSided) != 0;
    x.lightProxy = (s.flags & kInstanceLightProxy) != 0;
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

// Directional albedo of the GGX reflection lobe at cos(theta_v) = nv.
float3 lobeSpecularAlbedo(float* luts, BsdfLobes lobes, float roughness, float nv)
{
    float2 ab = dfgLut(luts, nv, roughness);
    return lobes.opaque * (ab.x * lobes.f0 + ab.y * lobes.f90) * lobes.compensation;
}

// Probability of following the specular lobe rather than the diffuse one: its share of the albedo.
float specularShare(float3 specularAlbedo, BsdfLobes lobes)
{
    float specular = luminance(specularAlbedo);
    float diffuse = luminance(lobes.diffuse);
    return specular + diffuse > 0.0 ? specular / (specular + diffuse) : 0.0;
}

// One VNDF sample of the GGX reflection lobe at normal `n` seen from `v`: direction `l` and weight
// f_spec * cos / pdf. False when the sample leaves the surface. Near-mirror lobes are widened to
// alpha 2e-3, where the pdf is still finite.
bool sampleSpecularLobe(BsdfLobes lobes, float3 n, float3 geometric, float3 v, float2 u, out float3 l,
                        out float3 weight)
{
    l = n;
    weight = float3(0.0);
    float nv = dot(n, v);
    if (nv <= kBsdfMinCos)
    {
        return false;
    }
    BsdfLobes b = lobes;
    b.alpha = max(b.alpha, 2e-3);
    float3 t;
    float3 bt;
    basis(n, t, bt);
    float3 hLocal = sampleVndf(float3(dot(v, t), dot(v, bt), nv), b.alpha, u);
    float3 h = t * hLocal.x + bt * hLocal.y + n * hLocal.z;
    l = reflect(-v, h);
    if (dot(l, geometric) <= 0.0 || dot(l, n) <= kBsdfMinCos)
    {
        return false;
    }
    float a2 = b.alpha * b.alpha;
    float pdf = smithG1(nv, a2) * ggxD(saturate(dot(n, h)), a2) / (4.0 * nv);
    if (!(pdf > 0.0))
    {
        return false;
    }
    weight = evaluateLobes(b, n, v, l).specular / pdf;
    return all(isfinite(weight));
}

// Indirect light hit `x` sends back: the cache for its diffuse lobe and, for its specular lobe,
// either the same light (rough dielectrics, whose specular lobe sees about what the diffuse one
// does) or, with probability equal to the specular share, one reflection ray ending at the next
// hit (NEE plus cache there). Tracing only glossy and metallic hits keeps the extra ray from
// stalling whole waves on the common rough surfaces.
// Indirect diffuse light at a front-facing hit whose cache cell no training path has reached: one
// cosine-sampled bounce ending in NEE plus the cache at the next hit. A moving object enters new
// cells every frame; without this its reflections go dark until the cache learns them.
float3 uncachedIndirect(FrameConstants* frame, PathVertex x, float lod, inout Random random)
{
    float3 direction = sampleDiffuseDirection(x.material.normal, x.geometric, random.next2());
    PathVertex y;
    if (!traceVertex(frame, offsetRayOrigin(x.position, x.geometric), direction, lod, y))
    {
        return x.lobes.diffuse * missRadiance(frame, direction);
    }
    return x.lobes.diffuse * (vertexDirect(frame, y, random) + cachedIndirect(frame, y));
}

// `traceMisses` adds that bounce on cache misses. spec_trace takes it: a reflection shows the miss
// directly. gi_trace does not: on A4 it cost 1.5 ms there, for light the denoiser spreads anyway.
float3 vertexIndirect(FrameConstants* frame, PathVertex x, float lod, bool traceMisses, inout Random random)
{
    float3 radiance = float3(0.0);
    if (x.cacheable && !cacheLookup(frame, x.position, x.geometric, radiance) && traceMisses)
    {
        radiance = uncachedIndirect(frame, x, lod, random);
    }
    float3 specular = lobeSpecularAlbedo(frame.bsdfLuts, x.lobes, x.material.roughness, dot(x.material.normal, x.v));
    if (x.material.roughness >= kSpecTraceMaxRoughness && all(x.lobes.diffuse > kMinCacheDiffuse))
    {
        return radiance * (1.0 + specular / x.lobes.diffuse);
    }
    float share = specularShare(specular, x.lobes);
    if (random.next() >= share)
    {
        return radiance;
    }
    float3 direction;
    float3 weight;
    if (!sampleSpecularLobe(x.lobes, x.material.normal, x.geometric, x.v, random.next2(), direction, weight))
    {
        return radiance;
    }
    weight /= share;
    PathVertex y;
    if (!traceVertex(frame, offsetRayOrigin(x.position, x.geometric), direction, lod, y))
    {
        return radiance + weight * missRadiance(frame, direction);
    }
    return radiance + weight * (vertexDirect(frame, y, random) + cachedIndirect(frame, y));
}
