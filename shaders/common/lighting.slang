// SPDX-License-Identifier: Apache-2.0
// The direct lighting of secondary path vertices (Charter §9.4, §10): one §4.1 selection sample
// and one shadow ray (common/trace.slang) per vertex. Primary surfaces use ReSTIR DI instead (docs/rendering.md §4.2).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/trace.slang";

// Shadow rays of contributions darker than this, in exposed luminance, are traced with a probability
// in proportion to it (docs/rendering.md §5.1): most of them light a distant or grazing surface that no
// pixel would show.
static const float kNeeRouletteExposed = 0.05;

// One NEE sample (§4.1) of the light `lobes` reflect towards `v` at a secondary path vertex `p`:
// one selection sample over every emitter, the full BSDF and one shadow ray. The sample has weight
// 1, except on emissive triangles with `specularShare` > 0: a continuation ray that samples the
// specular lobes with that probability collects those too, so their specular part takes the power
// heuristic. `geometric` is the geometric normal on the viewer's side, used to offset the shadow
// ray; light from behind it reaches only a diffuse transmitter (§3.1).
float3 sampleDirect(FrameConstants* frame, float3 p, float3 geometric, float3 n, float3 v, BsdfLobes lobes,
                    inout Random random, bool interfaceOnly = false, float specularShare = 0.0)
{
    uint kind;
    LightSample ls = sampleEmitters(frame, p, float3(random.next(), random.next2()), kind);
    bool behind = dot(ls.direction, geometric) <= 0.0;
    if (!ls.valid || (behind && !transmitsDiffuse(lobes)))
    {
        return float3(0.0);
    }
    BsdfValue f = evaluateLobes(lobes, n, v, ls.direction);
    float specularWeight = 1.0;
    if (kind == kEmitterTriangle && specularShare > 0.0 && !behind)
    {
        // The continuation's specular ray samples the same triangles (vertexIndirect): MIS.
        BsdfLobes b = widenedSpecular(lobes);
        float pdf = specularShare * specularLobePdf(b, specularLobePicks(b, dot(n, v)), n, v, ls.direction);
        specularWeight = pdf > 0.0 ? powerHeuristic(ls.pdf, pdf) : 1.0;
    }
    float3 contribution = (f.diffuse + f.specular * specularWeight) * ls.value;
    float3 origin = offsetRayOrigin(p, behind ? -geometric : geometric);
    if (!any(contribution > 0.0))
    {
        return float3(0.0);
    }
    float traced = luminance(contribution) * frame.exposure / kNeeRouletteExposed;
    if (traced < 1.0)
    {
        if (random.next() >= traced)
        {
            return float3(0.0);
        }
        contribution /= traced;
    }
    // Interface NEE stops at further glass (§9.5); only opaque vertices see through it.
    if (interfaceOnly)
    {
        return segmentClear(frame, origin, ls.direction, ls.distance, kTlasMaskOpaque | kTlasMaskTransmissive)
                   ? contribution : float3(0.0);
    }
    return contribution * shadowTransmittance(frame, origin, ls.direction, ls.distance);
}
