// SPDX-License-Identifier: Apache-2.0
// Phase 2 exit test: inline RayQuery against a one-triangle BLAS/TLAS. One orthographic ray per
// cell of a gridSize x gridSize grid over [-1, 1]^2 at z = 1, cast towards -Z; writes 1 on a
// triangle hit, 0 on a miss.

struct RayQueryParams
{
    uint* output;
    uint64_t accelerationStructure;
    uint gridSize;
    uint padding;
};

[[vk::push_constant]] ConstantBuffer<RayQueryParams> gParams;

[shader("compute")]
[numthreads(8, 8, 1)]
void computeMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gParams.gridSize || id.y >= gParams.gridSize)
    {
        return;
    }
    float2 cell = (float2(id.xy) + 0.5) / float(gParams.gridSize);
    RayDesc ray;
    ray.Origin = float3(cell.x * 2.0 - 1.0, 1.0 - cell.y * 2.0, 1.0);
    ray.Direction = float3(0.0, 0.0, -1.0);
    ray.TMin = 0.0;
    ray.TMax = 10.0;

    RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
    // Trace by device address: Intel Windows driver 32.0.101.9261 misses non-zero AS descriptor
    // slots (#231).
    query.TraceRayInline(RaytracingAccelerationStructure(gParams.accelerationStructure),
                         RAY_FLAG_NONE, 0xFF, ray);
    while (query.Proceed())
    {
    }
    uint hit = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? 1 : 0;
    gParams.output[id.y * gParams.gridSize + id.x] = hit;
}
