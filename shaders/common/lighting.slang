// SPDX-License-Identifier: Apache-2.0
// Direct lighting with inline RayQuery shadow rays (Charter §9.4, §10). Plain light sampling:
// every light is sampled once per call.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/bsdf.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/random.slang";
import "common/sampling.slang";

// True when nothing blocks the segment from `origin` along `direction` up to `distance`.
bool unoccluded(uint tlas, float3 origin, float3 direction, float distance)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = distance;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
    query.TraceRayInline(gAccelerationStructures[NonUniformResourceIndex(tlas)], RAY_FLAG_NONE, 0xFF, ray);
    while (query.Proceed())
    {
    }
    return query.CommittedStatus() == COMMITTED_NOTHING;
}

// Reflected radiance (nits) from every light at surface point `p` seen from direction `v`, one
// sample per light (common/lights.slang). `geometric` is the geometric normal on the viewer's
// side, used to offset shadow rays.
float3 directLighting(FrameConstants* frame, float3 p, float3 geometric, float3 v, MaterialSample m,
                      inout Random random)
{
    float3 origin = offsetRayOrigin(p, geometric);
    float3 radiance = float3(0.0);
    for (uint i = 0; i < frame.lightCount; ++i)
    {
        LightSample ls = sampleLight(frame.lights[i], p, random.next2());
        if (!ls.valid || dot(ls.direction, geometric) <= 0.0)
        {
            continue;
        }
        BsdfValue f = evaluateBsdf(frame.bsdfLuts, m, v, ls.direction, false);
        float3 contribution = (f.diffuse + f.specular) * ls.value;
        if (any(contribution > 0.0) && unoccluded(frame.tlas, origin, ls.direction, ls.distance))
        {
            radiance += contribution;
        }
    }
    return radiance;
}
