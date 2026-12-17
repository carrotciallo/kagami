// SPDX-License-Identifier: Apache-2.0
// Inline ray queries of the real-time path (docs/rendering.md §8.2, §8.3). Alpha-cutout instances
// are built with kInstanceForceNoOpaque, so their triangles reach the query loop as non-opaque
// candidates and are committed only where base-color alpha reaches the cutoff; every other
// instance is forced opaque and stays on the fast path (Charter §9.4). The reference path tracer
// keeps RAY_FLAG_FORCE_OPAQUE and skips cut-out texels itself. Shadow rays attenuate through
// transmissive instances as the reference's do (§9.5).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/material.slang";
import "common/microfacet.slang";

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

// Closest hit among the instances in `mask`; false on a miss.
bool traceClosest(FrameConstants* frame, RayDesc ray, uint mask, float lod, out TraceHit hit)
{
    hit = (TraceHit)0;
    RayQuery<RAY_FLAG_NONE> query;
    query.TraceRayInline(gAccelerationStructures[NonUniformResourceIndex(frame.tlas)], RAY_FLAG_NONE, mask, ray);
    while (query.Proceed())
    {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            cutoutCovered(frame, query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
                          query.CandidateTriangleBarycentrics(), lod))
        {
            query.CommitNonOpaqueTriangleHit();
        }
    }
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        return false;
    }
    hit.instance = query.CommittedInstanceID();
    hit.primitive = query.CommittedPrimitiveIndex();
    hit.barycentrics = query.CommittedTriangleBarycentrics();
    hit.distance = query.CommittedRayT();
    return true;
}

// The instance that blocks the segment from `origin` along `direction` up to `distance` among the
// instances in `mask` (the first one found), or kInvalidInstance when nothing does. Cut-out texels
// are tested at mip 0.
uint segmentBlocker(FrameConstants* frame, float3 origin, float3 direction, float distance, uint mask)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = distance;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
    query.TraceRayInline(gAccelerationStructures[NonUniformResourceIndex(frame.tlas)], RAY_FLAG_NONE, mask, ray);
    while (query.Proceed())
    {
        if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            cutoutCovered(frame, query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
                          query.CandidateTriangleBarycentrics(), 0.0))
        {
            query.CommitNonOpaqueTriangleHit();
        }
    }
    return query.CommittedStatus() == COMMITTED_NOTHING ? kInvalidInstance : query.CommittedInstanceID();
}

bool segmentClear(FrameConstants* frame, float3 origin, float3 direction, float distance, uint mask)
{
    return segmentBlocker(frame, origin, direction, distance, mask) == kInvalidInstance;
}

// Whether `instance` (possibly kInvalidInstance) moved since the previous frame.
bool movingInstance(FrameConstants* frame, uint instance)
{
    return instance != kInvalidInstance && (frame.instances[instance].flags & kInstanceMoving) != 0;
}

// Straight-line transmittance of a light sample (§8.3, §9.5), as the reference's shadow rays:
// opaque and cut-out geometry blocks; a transmissive surface passes base color * transmission *
// (1 - F), times Beer-Lambert where the ray leaves its volume; alpha-blended surfaces cast no
// shadows in Phase 7a. Frames without transmissive instances pay one any-hit query. Fog
// (common/fog.slang) attenuates the whole segment in closed form, inside glass too.
// `movingBlocker`: an opaque instance that moved since the previous frame blocks the segment.
float3 shadowTransmittance(FrameConstants* frame, float3 origin, float3 direction, float distance,
                           out bool movingBlocker)
{
    movingBlocker = false;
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
        uint tlas = opaque ? frame.tlas : frame.tlasTransmissive;
        RayQuery<RAY_FLAG_NONE> query;
        query.TraceRayInline(gAccelerationStructures[NonUniformResourceIndex(tlas)],
                             opaque ? RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH : RAY_FLAG_NONE,
                             opaque ? kTlasMaskOpaque : kTlasMaskTransmissive, ray);
        while (query.Proceed())
        {
            if (query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
                cutoutCovered(frame, query.CandidateInstanceID(), query.CandidatePrimitiveIndex(),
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
                movingBlocker = movingInstance(frame, query.CommittedInstanceID());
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
        uint instance = query.CommittedInstanceID();
        float hitDistance = query.CommittedRayT();
        float2 b = query.CommittedTriangleBarycentrics();
        InstanceRecord record = frame.instances[instance];
        MeshRecord mesh = frame.meshes[record.mesh];
        uint3 indices = primitiveIndices(mesh, record.blasLod, query.CommittedPrimitiveIndex());
        Surface s = interpolateSurface(frame, instance, indices, float3(1.0 - b.x - b.y, b.x, b.y), direction);
        MaterialSample m = evaluateMaterial(frame, s, 0.0);
        bool exiting = !s.frontFace && m.thickness > 0.0;
        float fresnel = fresnelDielectric(abs(dot(direction, m.normal)), exiting ? 1.0 / m.ior : m.ior);
        transmittance *= m.baseColor * (m.transmission * (1.0 - m.metallic) * (1.0 - fresnel));
        if (exiting)
        {
            transmittance *= volumeTransmittance(m, hitDistance);
        }
        if (all(transmittance <= 0.0))
        {
            return transmittance;
        }
        remaining -= hitDistance;
        origin = offsetRayOrigin(s.position, -s.geometricNormal);
    }
    return transmittance;
}

float3 shadowTransmittance(FrameConstants* frame, float3 origin, float3 direction, float distance)
{
    bool movingBlocker;
    return shadowTransmittance(frame, origin, direction, distance, movingBlocker);
}
