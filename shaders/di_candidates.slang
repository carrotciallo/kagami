// SPDX-License-Identifier: Apache-2.0
// ReSTIR DI steps 1-3 (docs/rendering.md §4.2): streaming RIS over light candidates, each resampled from a
// presampled light tile, and one BSDF candidate with balance-heuristic MIS, one shadow ray on the
// winner when a reservoir is reused, then temporal reuse of the previous frame's reservoir with
// confidence-weighted MIS. For finite emitters only; di_reuse samples the sun and the sky.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/gbuffer.slang";
import "common/geometry.slang";
import "common/lighting.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/restir_di_candidates.slang";
import "common/signals.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<DiCandidatesParams> gParams;

// Where dn_temporal holds fewer frames of direct light than this, a pixel takes kYoungLightCandidates light
// candidates: nothing has averaged their noise yet, and a lamp that lights up was grainy for a second. They come
// from all tiles: the pixels of a workgroup would share the noise of one, and the filter cannot hide that.
static const float kYoungHistory = 8.0;
static const uint kYoungLightCandidates = 4 * kDiLightCandidates;

// Initial candidates at `r`, drawn from light tile `tile`, or for a `young` pixel from all. Tile entries are independent draws of the
// light-sampling distribution, so a uniform pick among them is a light-sampling candidate. With
// `test`, the winner takes its shadow ray (step 2) and is dropped when occluded. `moving`: an instance
// that moved since the previous frame blocks it, or anything blocks an emitter that did.
DiReservoir initialReservoir(FrameConstants* frame, DiReceiver r, uint tile, bool young, bool test, inout Random random,
                             out bool moving)
{
    moving = false;
    DiStream stream = DiStream();
    bool bsdfWinner = false;
    uint candidates = young ? kYoungLightCandidates : kDiLightCandidates;
    const float lightCount = float(candidates * kDiCandidateDraws);
    float bsdfCount = r.material.roughness < kDiBsdfCandidateMaxRoughness ? 1.0 : 0.0;
    for (uint i = 0; i < candidates; ++i)
    {
        // Resampling within resampling (Talbot 2005): `chosen` stands for its draws with the weight
        // sum / proxy, whatever the proxy is, as long as it is positive wherever the target is.
        tile = young ? min(uint(random.next() * float(kDiTileCount)), kDiTileCount - 1) : tile;
        DiSample chosen = noSample();
        IncidentLight light = {};
        float chosenPdf = 0.0;
        float chosenProxy = 0.0;
        float sum = 0.0;
        for (uint j = 0; j < kDiCandidateDraws; ++j)
        {
            uint entry = min(uint(random.next() * float(kDiTileSize)), kDiTileSize - 1);
            float pdf;
            DiSample s = finishLightCandidate(frame, gParams.tiles[tile * kDiTileSize + entry], r.position,
                                              random.next2(), pdf);
            if (!(pdf > 0.0))
            {
                continue;
            }
            IncidentLight l = incidentLight(frame, s, r.position);
            float proxy = luminance(l.radiance) * max(dot(l.direction, r.material.normal), kDiProxyMinCosine);
            float weight = proxy / pdf;
            sum += weight;
            if (random.next() * sum < weight)
            {
                chosen = s;
                light = l;
                chosenPdf = pdf;
                chosenProxy = proxy;
            }
        }
        if (!(chosenProxy > 0.0))
        {
            continue;
        }
        float target = luminance(evaluateIncident(frame, chosen, light, r).value);
        float bsdfPdf = bsdfCount > 0.0 ? bsdfSamplePdf(frame, chosen, r, light.direction) : 0.0;
        float mixture = lightCount + bsdfPdf / chosenPdf;
        stream.add(chosen, target * sum / (chosenProxy * mixture), target, 0.0, random.next());
    }
    if (bsdfCount > 0.0)
    {
        float bsdfPdf;
        DiSample s = traceBsdfCandidate(frame, r, float3(random.next(), random.next2()), bsdfPdf);
        if (bsdfPdf > 0.0)
        {
            float target = targetPdf(frame, s, r);
            float mixture = lightCount * lightSamplePdf(frame, s, r.position) + bsdfPdf;
            bsdfWinner = stream.add(s, target / mixture, target, 0.0, random.next());
        }
    }
    DiReservoir reservoir = stream.finish();
    // The BSDF candidate's own ray already tested its visibility.
    if (test && reservoir.weight > 0.0 && !bsdfWinner)
    {
        DiEval e = evaluateSample(frame, reservoir.sample, r);
        uint blocker;
        if (all(receiverTransmittance(frame, r, e.direction, e.distance, blocker) <= 0.0))
        {
            moving = movingInstance(frame, blocker) || dynamicEmitter(frame, reservoir.sample);
            reservoir = emptyReservoir();
        }
    }
    reservoir.confidence = 1.0;
    return reservoir;
}

// Temporal reuse (step 3): combines `current` with the reprojected history at `previous`.
DiReservoir temporalReuse(FrameConstants* frame, DiReservoir current, DiReceiver r, DiHistory history,
                          float maxConfidence, inout Random random)
{
    DiReceiver previous = unpackSurface(frame, frame.bsdfLuts, history.surface, frame.prevOriginDelta);
    if (!similarSurfaces(frame, r, previous) || history.reservoir.confidence <= 0.0)
    {
        return current;
    }
    DiReservoir old = history.reservoir;
    old.sample.point += frame.prevOriginDelta;
    // The previous domain keeps the sample where it was; here it has moved with its emitter.
    DiSample moved = followEmitter(frame, old.sample);
    float cCurrent = current.confidence;
    float cOld = min(old.confidence, maxConfidence - cCurrent);

    // Generalized balance heuristic over the two domains, weighted by confidence.
    float currentHere = targetPdf(frame, current.sample, r);
    // Jitter can move the reprojected receiver across a shadow edge. Its history cannot
    // supply a sample hidden there; crediting it anyway darkens the newly lit side.
    float currentThere = visibleTargetPdf(frame, current.sample, previous);
    float oldHere = targetPdf(frame, moved, r);
    float oldThere = targetPdf(frame, old.sample, previous);
    float mCurrent = cCurrent * currentHere / max(cCurrent * currentHere + cOld * currentThere, 1e-30);
    float mOld = cOld * oldThere / max(cCurrent * oldHere + cOld * oldThere, 1e-30);

    DiStream stream = DiStream();
    stream.add(current.sample, mCurrent * currentHere * current.weight, currentHere, cCurrent, random.next());
    stream.add(moved, mOld * oldHere * old.weight, oldHere, cOld, random.next());
    return stream.finish();
}

[shader("compute")]
[numthreads(8, 8, 1)]
void diCandidatesMain(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    uint index = id.y * frame.extent.x + id.x;
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, id.xy));
    if (!r.valid || (frame.flags & kFrameDirectLighting) == 0 || frame.finiteProbability <= 0.0)
    {
        gParams.reservoirs[index] = emptyReservoir();
        return;
    }
    // One tile per workgroup, re-drawn every frame.
    Random tileRandom = Random(group.xy, frame.frameIndex, kRandomDiTile);
    uint tile = min(uint(tileRandom.next() * float(kDiTileCount)), kDiTileCount - 1);
    Random random = Random(id.xy, frame.frameIndex, kRandomDiCandidates);
    float2 previous = previousUnjitteredPixel(frame, id.xy, gStorageTextures[gParams.motion][id.xy].xy);
    bool seen = all(previous >= 0.0) && all(previous < float2(frame.prevInternalExtent));
    uint2 p = seen ? uint2(previous) : uint2(0);
    DiHistory* history = &gParams.history[p.y * frame.prevInternalExtent.x + p.x];
    bool uncovered = seen && (gParams.reuse & kDiReuseBlockers) != 0 &&
                     history.reservoir.sample.light == kDiLightNone &&
                     movingInstance(frame, history.reservoir.sample.normal);
    if (uncovered)
    {
        markSignal(gParams.emission, id.xy, kSignalUncovered);
    }
    bool young = gParams.directHistory != kNoDirectHistory &&
                 (uncovered || !seen || gStorageTextures[gParams.directHistory][p].a < kYoungHistory);
    bool moving;
    DiReservoir reservoir = initialReservoir(frame, r, tile, young, (gParams.reuse & (kDiReuseTemporal | kDiReuseSpatial)) != 0, random, moving);
    if (moving)
    {
        markSignal(gParams.emission, id.xy, kSignalDynamicDirect);
    }
    if (seen && (gParams.reuse & kDiReuseTemporal) != 0)
    {
        // Where a moving instance passed within the last frames, a history that found its light
        // occluded would dilute the light uncovered now for kDiMaxConfidence frames: a dark
        // trail behind the shadow. The age comes from earlier frames and the 3x3 neighborhood,
        // not from this sample's own visibility, which would bias penumbrae bright.
        bool dynamic = gParams.dynamic != kNoDynamicAge && unpackAges(gStorageTextures[gParams.dynamic][p].x).x > 0;
        reservoir = temporalReuse(frame, reservoir, r, *history,
                                  dynamic ? kDiDynamicConfidence : kDiMaxConfidence, random);
    }
    gParams.reservoirs[index] = reservoir;
}
