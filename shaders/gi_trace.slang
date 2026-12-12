// SPDX-License-Identifier: Apache-2.0
// ReSTIR GI initial sample and temporal reuse (docs/rendering.md §5.2). Every pixel traces one
// cosine-distributed ray; the hit's radiance towards the pixel is one NEE sample plus
// vertexIndirect, with no emission (ReSTIR DI owns the emitters, §4.1). A miss is shaded here directly and
// written to `indirect`; only hits become reservoir samples. The previous frame's reservoir at the
// reprojected pixel is then combined with confidence-weighted MIS (c <= 30), as in ReSTIR DI.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";
import "common/bsdf.slang";
import "common/gbuffer.slang";
import "common/geometry.slang";
import "common/path.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/restir_gi.slang";
import "common/sampling.slang";

[[vk::push_constant]] ConstantBuffer<GiTraceParams> gParams;

static const float kGiTextureLod = 2.0;

// The initial reservoir at `r`: one candidate whose area-measure pdf is the cosine pdf times G.
// A miss returns its environment light in `missed` instead.
GiReservoir initialReservoir<let kGlass : bool>(FrameConstants* frame, DiReceiver r,
                                                inout Random random, out BsdfValue missed)
{
    missed.diffuse = float3(0.0);
    missed.specular = float3(0.0);
    GiReservoir s = emptyGiReservoir();
    s.confidence = 1.0;
    // A thin diffuse transmitter sends a share of its rays out through its back (§3.1).
    float back = diffuseTransmissionShare(r.lobes);
    // Draws only for diffuse transmitters, so other materials keep their random sequence.
    bool behind = back > 0.0 && random.next() < back;
    float3 n = r.material.normal;
    float3 direction = behind ? sampleDiffuseDirection(-n, -r.geometric, random.next2())
                              : sampleDiffuseDirection(n, r.geometric, random.next2());
    float nl = dot(direction, n);
    float pdf = (behind ? back * max(-nl, kBsdfMinCos) + (1.0 - back) * max(nl, 0.0)
                        : (1.0 - back) * max(nl, kBsdfMinCos) + back * max(-nl, 0.0)) /
                kPi;
    PathVertex x;
    if (!traceVertex(frame, receiverOrigin(r, direction), direction, kGiTextureLod, kRayMaskAll, x))
    {
        BsdfValue f = evaluateLobes(indirectLobes(r), n, r.v, direction);
        float3 incident = missRadiance(frame, direction) / pdf;
        missed.diffuse = f.diffuse * incident;
        missed.specular = f.specular * incident;
        return s;
    }
    // Reconnect to the first interface, never through it to the far-side cache cell.
    s.position = x.position;
    s.normal = packOctahedral(x.geometric);
    float3 radiance = float3(0.0);
    float3 throughput = float3(1.0);
    bool shade = true;
    if (kGlass && x.lobes.dielectric > 0.0)
    {
        shade = followInterfaces(frame, kGiTextureLod, random, x, radiance, throughput);
    }
    if (shade)
    {
        radiance += throughput * (vertexDirect(frame, x, random) +
                                  vertexIndirect(frame, x, kGiTextureLod, random));
    }
    s.radiance = packRgb9e5(radiance);
    float g = geometryTerm(s, r);
    s.weight = g > 0.0 && giTarget(s, r) > 0.0 ? 1.0 / (pdf * g) : 0.0;
    s.weight = select(s.weight > 0.0 && !isinf(s.weight), s.weight, 0.0);
    return s;
}

// Temporal reuse: combines `current` with the previous frame's reservoir `old`, resampled for
// receiver `previous`.
GiReservoir temporalReuse(FrameConstants* frame, GiReservoir current, DiReceiver r, GiReservoir old,
                          DiReceiver previous, inout Random random)
{
    if (!similarSurfaces(r, previous) || old.confidence <= 0.0)
    {
        return current;
    }
    old.position += frame.prevOriginDelta;
    if (old.weight > 0.0 && !jacobianInRange(old, previous, r))
    {
        return current;
    }
    float cCurrent = current.confidence;
    float cOld = min(old.confidence, kGiMaxConfidence - cCurrent);
    float currentHere = giTarget(current, r);
    float currentThere = jacobianInRange(current, r, previous) ? giTarget(current, previous) : 0.0;
    float oldHere = giTarget(old, r);
    float oldThere = giTarget(old, previous);
    float mCurrent = cCurrent * currentHere / max(cCurrent * currentHere + cOld * currentThere, 1e-30);
    float mOld = cOld * oldThere / max(cCurrent * oldHere + cOld * oldThere, 1e-30);

    GiStream stream = GiStream();
    stream.add(current, mCurrent * currentHere * current.weight, currentHere, cCurrent, random.next());
    stream.add(old, mOld * oldHere * old.weight, oldHere, cOld, random.next());
    return stream.finish();
}

void giTrace<let kGlass : bool>(uint3 id)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    uint index = id.y * frame.extent.x + id.x;
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, id.xy));
    if (!r.valid || (frame.flags & kFrameIndirectLighting) == 0)
    {
        gParams.reservoirs[index] = emptyGiReservoir();
        return;
    }
    Random random = Random(id.xy, frame.frameIndex, 7);
    BsdfValue missed;
    GiReservoir reservoir = initialReservoir<kGlass>(frame, r, random, missed);
    addDiffuse(gParams.signals, id.xy, missed.diffuse, kMaxHitDistance, frame.exposure);
    addSpecular(gParams.signals, id.xy, missed.specular, kMaxHitDistance, frame.exposure);
    if (gParams.temporal != 0)
    {
        float2 previous = previousPixel(frame, id.xy, gStorageTextures[gParams.motion][id.xy].xy);
        if (all(previous >= 0.0) && all(previous < float2(frame.prevInternalExtent)))
        {
            uint p = uint(previous.y) * frame.prevInternalExtent.x + uint(previous.x);
            DiReceiver there = unpackSurface(frame.bsdfLuts, gParams.surfaces[p].surface, frame.prevOriginDelta);
            reservoir = temporalReuse(frame, reservoir, r, gParams.history[p], there, random);
        }
    }
    gParams.reservoirs[index] = reservoir;
}

// Keep interface tracing out of the opaque kernel's register footprint and its SPIR-V (§3.1, §12).
// `kGlass` has to be a compile-time value: with a runtime bool the opaque module kept the
// interface loop's ray queries, and RADV reserves LDS for each one before removing dead code.
[shader("compute")]
[numthreads(8, 8, 1)]
void giTraceMain(uint3 id : SV_DispatchThreadID)
{
    giTrace<false>(id);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void giTraceGlassMain(uint3 id : SV_DispatchThreadID)
{
    giTrace<true>(id);
}
