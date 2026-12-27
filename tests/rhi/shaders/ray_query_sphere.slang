// SPDX-License-Identifier: Apache-2.0
// Ray-only diagnostic shader for issue #65: traces deterministic rays against a single
// acceleration structure and records the raw committed hit attributes (instance ID, primitive
// index, barycentrics, front-face flag, and hit distance t) without shading or secondary bounces.

struct RayInput
{
    float3 origin;
    float tMin;
    float3 direction;
    float tMax;
};

struct RayHitOutput
{
    uint hit;
    uint instance;
    uint primitive;
    uint frontFace;
    float2 barycentrics;
    float t;
    uint padding;
};

struct RayQuerySphereParams
{
    RayInput* rays;
    RayHitOutput* hits;
    uint64_t accelerationStructure;
    uint rayCount;
    uint padding;
};

[[vk::push_constant]] ConstantBuffer<RayQuerySphereParams> gParams;

[shader("compute")]
[numthreads(64, 1, 1)]
void computeMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gParams.rayCount)
    {
        return;
    }
    RayInput input = gParams.rays[id.x];
    RayDesc ray;
    ray.Origin = input.origin;
    ray.Direction = input.direction;
    ray.TMin = input.tMin;
    ray.TMax = input.tMax;

    RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
    // Trace by device address: Intel Windows driver 32.0.101.9261 misses non-zero AS descriptor
    // slots (#231).
    query.TraceRayInline(RaytracingAccelerationStructure(gParams.accelerationStructure),
                         RAY_FLAG_NONE, 0xFF, ray);
    while (query.Proceed())
    {
    }

    RayHitOutput output;
    if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        output.hit = 1u;
        output.instance = query.CommittedInstanceID();
        output.primitive = query.CommittedPrimitiveIndex();
        output.frontFace = query.CommittedTriangleFrontFace() ? 1u : 0u;
        output.barycentrics = query.CommittedTriangleBarycentrics();
        output.t = query.CommittedRayT();
    }
    else
    {
        output.hit = 0u;
        output.instance = 0u;
        output.primitive = 0u;
        output.frontFace = 0u;
        output.barycentrics = float2(0.0, 0.0);
        output.t = 0.0;
    }
    output.padding = 0u;
    gParams.hits[id.x] = output;
}
