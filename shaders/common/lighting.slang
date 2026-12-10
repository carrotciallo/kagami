// SPDX-License-Identifier: Apache-2.0
// Shadow rays and the direct lighting of secondary path vertices (Charter §9.4, §10): one §4.1
// selection sample per vertex. Primary surfaces use ReSTIR DI instead (docs/rendering.md §4.2).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/bsdf.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/lights.slang";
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

// One NEE sample (§4.1) of the light `lobes` reflect towards `v` at a secondary path vertex `p`:
// one selection sample over every emitter, the full BSDF and one shadow ray. Nothing else reaches
// emitters from these vertices, so the sample has weight 1. `geometric` is the geometric normal on
// the viewer's side, used to offset the shadow ray.
float3 sampleDirect(FrameConstants* frame, float3 p, float3 geometric, float3 n, float3 v, BsdfLobes lobes,
                    inout Random random)
{
    uint kind;
    LightSample ls = sampleEmitters(frame, p, float3(random.next(), random.next2()), kind);
    if (!ls.valid || dot(ls.direction, geometric) <= 0.0)
    {
        return float3(0.0);
    }
    BsdfValue f = evaluateLobes(lobes, n, v, ls.direction);
    float3 contribution = (f.diffuse + f.specular) * ls.value;
    if (any(contribution > 0.0) && unoccluded(frame.tlas, offsetRayOrigin(p, geometric), ls.direction, ls.distance))
    {
        return contribution;
    }
    return float3(0.0);
}
