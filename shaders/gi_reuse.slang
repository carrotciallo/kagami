// SPDX-License-Identifier: Apache-2.0
// ReSTIR GI spatial reuse and shading (docs/rendering.md §5.2): one spatial pass over 1 neighbor
// in a 24 px disk with confidence-weighted pairwise MIS, neighbors whose reconnection Jacobian
// leaves [1/10, 10] rejected; then gi_shade's final visibility ray from the pixel to the selected
// hit, so reuse cannot carry light through thin walls. The diffuse lobe, and the specular lobe of
// pixels at or above the §5.3 roughness cutoff, are added to `indirect`; the reservoir is kept for
// the next frame's temporal reuse.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";
import "common/bsdf.slang";
import "common/gbuffer.slang";
import "common/geometry.slang";
import "common/lighting.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/restir_gi.slang";
import "common/sampling.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<GiReuseParams> gParams;

static const float kGoldenAngle = 2.39996323;

// Whether the sample's hit is visible from `r`. Both ends are offset off their surfaces: a sample
// millimetres from the receiver, which the cos / d^2 of the target favours in corners, is
// otherwise occluded by the surface it lies on.
bool visibleFrom(FrameConstants* frame, DiReceiver r, GiReservoir s)
{
    float3 origin = receiverOrigin(r, s.position - r.position);
    float3 toHit = offsetRayOrigin(s.position, unpackOctahedral(s.normal)) - origin;
    float distance = length(toHit);
    return distance > 0.0 && segmentClear(frame, origin, toHit / distance, distance, kRayMaskAll);
}

// The target of `s` at `r` if `from` could have produced it there, else 0.
float shiftedTarget(GiReservoir s, DiReceiver from, DiReceiver r)
{
    return jacobianInRange(s, from, r) ? giTarget(s, r) : 0.0;
}

GiReservoir spatialReuse(FrameConstants* frame, uint2 pixel, GiReservoir canonical, DiReceiver r,
                         inout Random random)
{
    uint2 neighbors[kGiSpatialNeighbors];
    uint count = 0;
    float total = canonical.confidence;
    float rotation = random.next() * 2.0 * kPi;
    for (uint k = 0; k < kGiSpatialNeighbors; ++k)
    {
        float radius = kGiSpatialRadius * sqrt((float(k) + random.next()) / float(kGiSpatialNeighbors));
        float angle = rotation + float(k) * kGoldenAngle;
        int2 p = int2(pixel) + int2(round(radius * float2(cos(angle), sin(angle))));
        if (any(p < 0) || any(p >= int2(frame.extent)) || all(p == int2(pixel)))
        {
            continue;
        }
        GiReservoir n = gParams.reservoirs[uint(p.y) * frame.extent.x + uint(p.x)];
        if (n.confidence <= 0.0)
        {
            continue;
        }
        DiReceiver there = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, uint2(p)));
        if (!similarSurfaces(r, there))
        {
            continue;
        }
        neighbors[count++] = uint2(p);
        total += n.confidence;
    }
    if (count == 0)
    {
        return canonical;
    }

    float cCanonical = canonical.confidence / float(count);
    float canonicalHere = giTarget(canonical, r);
    float mCanonical = 0.0;
    GiStream stream = GiStream();
    for (uint i = 0; i < count; ++i)
    {
        GiReservoir n = gParams.reservoirs[neighbors[i].y * frame.extent.x + neighbors[i].x];
        DiReceiver there = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, neighbors[i]));
        float pair = (n.confidence + cCanonical) / total;
        float neighborHere = shiftedTarget(n, there, r);
        float neighborThere = giTarget(n, there);
        float m = pair * n.confidence * neighborThere /
                  max(n.confidence * neighborThere + cCanonical * neighborHere, 1e-30);
        stream.add(n, m * neighborHere * n.weight, neighborHere, n.confidence, random.next());
        float own = cCanonical * canonicalHere;
        if (own > 0.0)
        {
            // The neighbor only produces samples it sees: without its visibility here, samples
            // hidden from it would take MIS weight from the canonical technique and darken it.
            float canonicalThere = shiftedTarget(canonical, r, there);
            if (canonicalThere > 0.0 && !visibleFrom(frame, there, canonical))
            {
                canonicalThere = 0.0;
            }
            mCanonical += pair * own / (own + n.confidence * canonicalThere);
        }
    }
    stream.add(canonical, mCanonical * canonicalHere * canonical.weight, canonicalHere, canonical.confidence,
               random.next());
    return stream.finish();
}

[shader("compute")]
[numthreads(8, 8, 1)]
void giReuseMain(uint3 id : SV_DispatchThreadID)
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
        gParams.history[index] = emptyGiReservoir();
        return;
    }
    Random random = Random(id.xy, frame.frameIndex, 9);
    GiReservoir reservoir = spatialReuse(frame, id.xy, gParams.reservoirs[index], r, random);
    BsdfValue value = evaluateGi(reservoir, r);
    if (reservoir.weight > 0.0 && any(value.diffuse + value.specular > 0.0) && visibleFrom(frame, r, reservoir))
    {
        float distance = length(reservoir.position - r.position);
        addDiffuse(gParams.signals, id.xy, value.diffuse * reservoir.weight, distance, frame.exposure);
        addSpecular(gParams.signals, id.xy, value.specular * reservoir.weight, distance, frame.exposure);
    }
    else
    {
        // Occluded here: keep the confidence but not the sample.
        float c = reservoir.confidence;
        reservoir = emptyGiReservoir();
        reservoir.confidence = c;
    }
    gParams.history[index] = reservoir;
}
