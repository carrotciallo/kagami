// SPDX-License-Identifier: Apache-2.0
// The direct lighting of secondary path vertices (Charter §9.4, §10): one §4.1 selection sample
// and one shadow ray (common/trace.slang) per vertex. Primary surfaces use ReSTIR DI instead (docs/rendering.md §4.2).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/bsdf.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/trace.slang";

// One NEE sample (§4.1) of the light `lobes` reflect towards `v` at a secondary path vertex `p`:
// one selection sample over every emitter, the full BSDF and one shadow ray. Nothing else reaches
// emitters from these vertices, so the sample has weight 1. `geometric` is the geometric normal on
// the viewer's side, used to offset the shadow ray; light from behind it reaches only a diffuse
// transmitter (§3.1).
float3 sampleDirect(FrameConstants* frame, float3 p, float3 geometric, float3 n, float3 v, BsdfLobes lobes,
                    inout Random random, bool interfaceOnly = false)
{
    uint kind;
    LightSample ls = sampleEmitters(frame, p, float3(random.next(), random.next2()), kind);
    bool behind = dot(ls.direction, geometric) <= 0.0;
    if (!ls.valid || (behind && !transmitsDiffuse(lobes)))
    {
        return float3(0.0);
    }
    BsdfValue f = evaluateLobes(lobes, n, v, ls.direction);
    float3 contribution = (f.diffuse + f.specular) * ls.value;
    float3 origin = offsetRayOrigin(p, behind ? -geometric : geometric);
    if (!any(contribution > 0.0))
    {
        return float3(0.0);
    }
    // Interface NEE stops at further glass (§9.5); only opaque vertices see through it.
    if (interfaceOnly)
    {
        return segmentClear(frame, origin, ls.direction, ls.distance, kTlasMaskOpaque | kTlasMaskTransmissive)
                   ? contribution : float3(0.0);
    }
    return contribution * shadowTransmittance(frame, origin, ls.direction, ls.distance);
}
