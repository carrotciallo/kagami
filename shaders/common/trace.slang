// SPDX-License-Identifier: Apache-2.0
// Inline ray queries of the real-time path (docs/rendering.md §8.2, §8.3). Alpha-cutout instances
// are built with kInstanceForceNoOpaque, so their triangles reach the query loop as non-opaque
// candidates and are committed only where base-color alpha reaches the cutoff; every other
// instance is forced opaque and stays on the fast path (Charter §9.4). The reference path tracer
// keeps RAY_FLAG_FORCE_OPAQUE and skips cut-out texels itself. Shadow rays attenuate through
// transmissive instances as the reference's do (§9.5).

import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/material.slang";
import "common/microfacet.slang";
import "common/mirror_lights.slang";

static const uint kMaxShadowInterfaces = 4;

struct TraceHit
{
    uint instance;
    uint primitive;
    float2 barycentrics; // (w1, w2) of the BLAS triangle.
    float distance;
};

// Whether the alpha-cutout triangle `primitive` of `instance` is covered at barycentrics `b`, with
// the texture sampled at mip `lod`: the level the caller shades the hit at.
bool cutoutCovered(FrameConstants* frame, uint instance, uint primitive, float2 b, float lod)
{
    InstanceRecord record = frame.instances[instance];
    MeshRecord mesh = frame.meshes[record.mesh];
    uint3 i = primitiveIndices(mesh, record.blasLod, primitive);
    float2 uv = mesh.vertices[i.x].uv * (1.0 - b.x - b.y) + mesh.vertices[i.y].uv * b.x +
                mesh.vertices[i.z].uv * b.y;
    MaterialRecord m = frame.materials[record.material];
    return baseColorAlpha(m, uv, float2(0.0), float2(0.0), lod) >= alphaCutoff(m);
}

// Cut-out triangles a ray tests on a lighting grid (docs/rendering.md §4.2) before it takes the
// closest hit so far. The crown of a tree puts tens of cards in its way, and the pass waits for the
// ray that meets the most; which of its leaves a ray finds shows nowhere.
static const uint kMaxCutoutTests = 16;

// Closest hit among the instances in `mask`; false on a miss.
bool traceClosest(FrameConstants* frame, RayDesc ray, uint mask, float lod, out TraceHit hit)
{
    hit = (TraceHit)0;
    RayQuery<RAY_FLAG_NONE> query;
    // Trace by device address: Intel Windows driver 32.0.101.9261 misses non-zero AS descriptor
    // slots (#231).
    query.TraceRayInline(RaytracingAccelerationStructure(frame.tlas), RAY_FLAG_NONE, mask, ray);
    uint most = (frame.flags & kFrameLightingGrid) != 0 ? kMaxCutoutTests : 0xffffffffu;
    for (uint tests = 0; query.Proceed(); ++tests)
    {
        if (tests >= most && query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
        {
            query.Abort();
            break;
        }
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            cutoutCovered(frame, tracedInstance(frame, query.CandidateInstanceID(), query.CandidateGeometryIndex()),
                              query.CandidatePrimitiveIndex(),
                          query.CandidateTriangleBarycentrics(), lod))
        {
            query.CommitNonOpaqueTriangleHit();
        }
    }
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        return false;
    }
    hit.instance = tracedInstance(frame, query.CommittedInstanceID(), query.CommittedGeometryIndex());
    hit.primitive = query.CommittedPrimitiveIndex();
    hit.barycentrics = query.CommittedTriangleBarycentrics();
    hit.distance = query.CommittedRayT();
    return true;
}

// Whether no instance in `mask` blocks the segment from `origin` along `direction` up to
// `distance`, nor the rest of the way over the mirrors of `mirrorLight`. Cut-out texels are tested at mip 0.
bool segmentClear(FrameConstants* frame, float3 origin, float3 direction, float distance, uint mask,
                  uint mirrorLight = kNoMirrorLight)
{
    uint mirrors = mirrorLight == kNoMirrorLight ? 0 : frame.mirrorLights[mirrorLight].mirrorCount;
    [loop]
    while (true)
    {
        RayDesc ray;
        ray.Origin = origin;
        ray.Direction = direction;
        ray.TMin = 0.0;
        ray.TMax = distance;
        RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
        // Trace by device address: Intel Windows driver 32.0.101.9261 misses non-zero AS descriptor
        // slots (#231).
        query.TraceRayInline(RaytracingAccelerationStructure(frame.tlas), RAY_FLAG_NONE, mask, ray);
        while (query.Proceed())
        {
            if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
                cutoutCovered(frame, tracedInstance(frame, query.CandidateInstanceID(), query.CandidateGeometryIndex()),
                              query.CandidatePrimitiveIndex(),
                              query.CandidateTriangleBarycentrics(), 0.0))
            {
                query.CommitNonOpaqueTriangleHit();
            }
        }
        if (query.CommittedStatus() != COMMITTED_NOTHING || mirrors == 0)
        {
            return query.CommittedStatus() == COMMITTED_NOTHING;
        }
        distance = followMirrorLight(frame, frame.mirrorLights[mirrorLight], --mirrors, origin, direction);
    }
}

// Whether `instance` (possibly kInvalidInstance) moved since the previous frame.
bool movingInstance(FrameConstants* frame, uint instance)
{
    return instance != kInvalidInstance && (frame.instances[instance].flags & kInstanceMoving) != 0;
}

// What the surface of a transmissive material at `s` lets straight through along `direction`, and the volume
// that ends there after `distance` (docs/rendering.md §9.5). Without what evaluateMaterial adds and shadows
// hardly show: normal maps, waves and decals. Evaluating all of it took a quarter of di_reuse.
float3 interfaceTransmittance(FrameConstants* frame, Surface s, float3 direction, float distance)
{
    MaterialRecord m = frame.materials[s.material];
    MaterialExtension e = frame.materialExtensions[s.material];
    float3 baseColor = m.baseColorFactor.rgb;
    if (m.baseColorTexture != 0)
    {
        baseColor *= sampleTexture(m.baseColorTexture, m.sampler, s, 0.0).rgb;
    }
    float metallic = m.metallic;
    if (m.metalRoughTexture != 0 && metallic > 0.0)
    {
        metallic *= sampleTexture(m.metalRoughTexture, m.sampler, s, 0.0).b;
    }
    float transmission = e.transmission;
    if (e.transmissionTexture != 0)
    {
        transmission *= sampleTexture(e.transmissionTexture, m.sampler, s, 0.0).r;
    }
    // Only whether there is a volume counts, so no thickness texture.
    bool exiting = !s.frontFace && e.thickness > 0.0;
    float fresnel = fresnelDielectric(abs(dot(direction, s.normal)), exiting ? 1.0 / e.ior : e.ior);
    float3 passed = max(rec709ToRec2020(baseColor), float3(0.0)) *
                    (transmission * (1.0 - saturate(metallic)) * (1.0 - fresnel));
    if (exiting && e.attenuationDistance > 0.0)
    {
        passed *= pow(saturate(rec709ToRec2020(e.attenuationColor)), float3(distance / e.attenuationDistance));
    }
    return passed;
}

// Straight-line transmittance of a light sample (§8.3, §9.5), as the reference's shadow rays:
// opaque and cut-out geometry blocks; a transmissive surface passes base color * transmission *
// (1 - F), times Beer-Lambert where the ray leaves its volume; alpha-blended surfaces cast no
// shadows in Phase 7a. Frames without transmissive instances pay one any-hit query. Fog
// (common/fog.slang) attenuates the whole segment in closed form, inside glass too.
// `blocker`: the opaque instance that blocks the segment, or kInvalidInstance.
// `blockerDistance`: to an opaque blocker, not always the nearest; negative without one.
float3 segmentTransmittance(FrameConstants* frame, float3 origin, float3 direction, float distance,
                            out uint blocker, out float blockerDistance)
{
    blocker = kInvalidInstance;
    blockerDistance = -1.0;
    float3 transmittance = float3(1.0);
    float remaining = distance;
    bool walk = kExtendedMaterials && (frame.flags & kFrameTransmissive) != 0;
    // Step 0 is the opaque any-hit ray on the full TLAS; later steps walk tlasTransmissive. One
    // TraceRayInline serves both: RADV inlines a whole traversal loop at every call site, and two
    // of them at each of this function's inlined uses cost occupancy (docs/rendering.md §9.5).
    [loop]
    for (uint i = 0; i <= kMaxShadowInterfaces; ++i)
    {
        bool opaque = i == 0;
        RayDesc ray;
        ray.Origin = origin;
        ray.Direction = direction;
        ray.TMin = 0.0;
        ray.TMax = remaining;
        uint64_t tlas = opaque ? frame.tlas : frame.tlasTransmissive;
        RayQuery<RAY_FLAG_NONE> query;
        // Trace by device address: Intel Windows driver 32.0.101.9261 misses non-zero AS
        // descriptor slots (#231).
        query.TraceRayInline(RaytracingAccelerationStructure(tlas),
                             opaque ? RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH : RAY_FLAG_NONE,
                             opaque ? kTlasMaskOpaque : kTlasMaskTransmissive, ray);
        while (query.Proceed())
        {
            if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
                cutoutCovered(frame, tracedInstance(frame, query.CandidateInstanceID(), query.CandidateGeometryIndex()),
                              query.CandidatePrimitiveIndex(),
                              query.CandidateTriangleBarycentrics(), 0.0))
            {
                query.CommitNonOpaqueTriangleHit();
            }
        }
        bool hit = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
        if (opaque)
        {
            if (hit)
            {
                blocker = tracedInstance(frame, query.CommittedInstanceID(), query.CommittedGeometryIndex());
                blockerDistance = query.CommittedRayT();
                return float3(0.0);
            }
            transmittance = float3(fogTransmittance(frame, origin, direction, distance));
            if (!walk)
            {
                return transmittance;
            }
            continue;
        }
        if (!hit)
        {
            return transmittance;
        }
        uint instance = tracedInstance(frame, query.CommittedInstanceID(), query.CommittedGeometryIndex());
        float hitDistance = query.CommittedRayT();
        float2 b = query.CommittedTriangleBarycentrics();
        InstanceRecord record = frame.instances[instance];
        MeshRecord mesh = frame.meshes[record.mesh];
        uint3 indices = primitiveIndices(mesh, record.blasLod, query.CommittedPrimitiveIndex());
        Surface s = interpolateSurface(frame, instance, indices, float3(1.0 - b.x - b.y, b.x, b.y), direction);
        transmittance *= interfaceTransmittance(frame, s, direction, hitDistance);
        if (all(transmittance <= 0.0))
        {
            return transmittance;
        }
        remaining -= hitDistance;
        origin = leaveSurface(s, -s.geometricNormal);
    }
    return transmittance;
}

// segmentTransmittance over the whole way to a light, which leads over the mirrors of `mirrorLight` after
// `distance` (common/mirror_lights.slang). `blockerDistance` is measured along the way.
float3 shadowTransmittance(FrameConstants* frame, float3 origin, float3 direction, float distance, uint mirrorLight,
                           out uint blocker, out float blockerDistance)
{
    float3 transmittance = float3(1.0);
    float before = 0.0;
    uint mirrors = mirrorLight == kNoMirrorLight ? 0 : frame.mirrorLights[mirrorLight].mirrorCount;
    [loop]
    while (true)
    {
        transmittance *= segmentTransmittance(frame, origin, direction, distance, blocker, blockerDistance);
        blockerDistance += blockerDistance >= 0.0 ? before : 0.0;
        if (mirrors == 0 || all(transmittance <= 0.0))
        {
            return transmittance;
        }
        before += distance;
        distance = followMirrorLight(frame, frame.mirrorLights[mirrorLight], --mirrors, origin, direction);
    }
}

float3 shadowTransmittance(FrameConstants* frame, float3 origin, float3 direction, float distance,
                           uint mirrorLight = kNoMirrorLight)
{
    uint blocker;
    float blockerDistance;
    return shadowTransmittance(frame, origin, direction, distance, mirrorLight, blocker, blockerDistance);
}
