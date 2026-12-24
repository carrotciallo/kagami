// SPDX-License-Identifier: Apache-2.0
// ReSTIR DI steps 4-5 (docs/rendering.md §4.2): one spatial pass over 2 neighbors in a 30 px disk
// with confidence-weighted, visibility-aware pairwise MIS, then one shadow ray on the result. The
// direct lighting is added to the resolve pass's emission, and the reservoir is kept with its
// surface for the next frame's temporal reuse.
//
// Visibility (owner decision 2026-12-09, §17 Q1): every reservoir holds only samples visible from
// its own pixel (initial winners and final results are ray-tested), so each pixel's domain is its
// visible set. The canonical sample's pairwise terms therefore test visibility from each neighbor
// (one ray each); without it the MIS weights assume coverage the neighbors cannot provide, which
// measured 17.8 % off on the R-DI emissive-triangle scene. Neighbor samples need no extra ray: they
// are visible where they came from, and the final ray tests them here.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";
import "common/color.slang";
import "common/gbuffer.slang";
import "common/geometry.slang";
import "common/lighting.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/indirect.slang";
import "common/sampling.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<DiReuseParams> gParams;

static const float kGoldenAngle = 2.39996323;

// Pairwise MIS (Bitterli 2022, with confidence weights): neighbor i and the canonical pixel share a
// pair whose weight is (c_i + c_c / K) / C, split between them by a two-domain balance heuristic.
// The pair weights sum to 1, so the MIS weights do too.
DiReservoir spatialReuse(FrameConstants* frame, uint2 pixel, DiReservoir canonical, DiReceiver r,
                         inout Random random)
{
    uint2 neighbors[kDiSpatialNeighbors];
    uint count = 0;
    float total = canonical.confidence;
    float rotation = random.next() * 2.0 * kPi;
    for (uint k = 0; k < kDiSpatialNeighbors; ++k)
    {
        float radius = kDiSpatialRadius * sqrt((float(k) + random.next()) / float(kDiSpatialNeighbors));
        float angle = rotation + float(k) * kGoldenAngle;
        int2 p = int2(pixel) + int2(round(radius * float2(cos(angle), sin(angle))));
        if (any(p < 0) || any(p >= int2(frame.extent)) || all(p == int2(pixel)))
        {
            continue;
        }
        DiReservoir n = gParams.reservoirs[uint(p.y) * frame.extent.x + uint(p.x)];
        if (n.confidence <= 0.0 || !similarSurfaces(r, receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, uint2(p)))))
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
    float canonicalHere = targetPdf(frame, canonical.sample, r);
    float mCanonical = 0.0;
    DiStream stream = DiStream();
    for (uint i = 0; i < count; ++i)
    {
        DiReservoir n = gParams.reservoirs[neighbors[i].y * frame.extent.x + neighbors[i].x];
        DiReceiver there = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, neighbors[i]));
        float pair = (n.confidence + cCanonical) / total;
        float neighborHere = targetPdf(frame, n.sample, r);
        float neighborThere = targetPdf(frame, n.sample, there);
        float m = pair * n.confidence * neighborThere /
                  max(n.confidence * neighborThere + cCanonical * neighborHere, 1e-30);
        stream.add(n.sample, m * neighborHere * n.weight, neighborHere, n.confidence, random.next());
        float own = cCanonical * canonicalHere;
        if (own > 0.0)
        {
            float canonicalThere = visibleTargetPdf(frame, canonical.sample, there);
            mCanonical += pair * own / (own + n.confidence * canonicalThere);
        }
    }
    stream.add(canonical.sample, mCanonical * canonicalHere * canonical.weight, canonicalHere,
               canonical.confidence, random.next());
    return stream.finish();
}

[shader("compute")]
[numthreads(8, 8, 1)]
void diReuseMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    uint index = id.y * frame.extent.x + id.x;
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, id.xy));
    DiHistory history;
    history.surface = packSurface(r);
    history.reservoir = emptyReservoir();
    if (!r.valid || (frame.flags & kFrameDirectLighting) == 0)
    {
        gParams.history[index] = history;
        return;
    }
    Random random = Random(id.xy, frame.frameIndex, kRandomDiReuse);
    DiReservoir reservoir = gParams.reservoirs[index];
    if (gParams.spatial != 0)
    {
        reservoir = spatialReuse(frame, id.xy, reservoir, r, random);
    }
    DiEval e = evaluateSample(frame, reservoir.sample, r);
    float3 transmittance = float3(0.0);
    if (reservoir.weight > 0.0 && any(e.value > 0.0))
    {
        bool moving;
        transmittance = shadowTransmittance(frame, receiverOrigin(r, e.direction), e.direction, e.distance, moving);
        if (moving || dynamicEmitter(frame, reservoir.sample))
        {
            markSignal(gParams.signals.emission, id.xy, kSignalDynamic);
        }
    }
    if (any(transmittance > 0.0))
    {
        float3 diffuse = e.diffuse * transmittance * reservoir.weight;
        float3 specular = e.specular * transmittance * reservoir.weight;
        float3 direct = float3(0.0);
        if (any(r.material.subsurfaceRadius > 0.0))
        {
            // The subsurface pass replaces the diffuse signal, direct light included.
            addDiffuse(gParams.signals, id.xy, diffuse, e.distance, frame.exposure);
        }
        else
        {
            direct += diffuse;
        }
        if (roughSpecular(r))
        {
            direct += specular;
        }
        else
        {
            // A smooth lobe's direct highlight moves with the reflection: it stays with it.
            addSpecular(gParams.signals, id.xy, specular, e.distance, frame.exposure);
        }
        addDirect(gParams.signals, id.xy, direct, frame.exposure);
    }
    else
    {
        // Occluded here: keep the confidence but not the sample, as for an occluded initial winner.
        reservoir.sample = noSample();
        reservoir.weight = 0.0;
    }
    history.reservoir = reservoir;
    gParams.history[index] = history;
}
