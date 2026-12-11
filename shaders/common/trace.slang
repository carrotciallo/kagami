// SPDX-License-Identifier: Apache-2.0
// Inline ray queries of the real-time path (docs/rendering.md §8.2, §8.3). Alpha-cutout instances
// are built with kInstanceForceNoOpaque, so their triangles reach the query loop as non-opaque
// candidates and are committed only where base-color alpha reaches the cutoff; every other
// instance is forced opaque and stays on the fast path (Charter §9.4). The reference path tracer
// keeps RAY_FLAG_FORCE_OPAQUE and skips cut-out texels itself.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/geometry.slang";
import "common/material.slang";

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
    uint3 i = primitiveIndices(mesh, primitive);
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

// True when nothing among the instances in `mask` blocks the segment from `origin` along
// `direction` up to `distance`. Cut-out texels are tested at mip 0.
bool segmentClear(FrameConstants* frame, float3 origin, float3 direction, float distance, uint mask)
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
    return query.CommittedStatus() == COMMITTED_NOTHING;
}

// Shadow-ray visibility (§8.3): alpha-blended surfaces cast no shadows in Phase 7a.
bool unoccluded(FrameConstants* frame, float3 origin, float3 direction, float distance)
{
    return segmentClear(frame, origin, direction, distance, kRayMaskShadow);
}
