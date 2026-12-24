// SPDX-License-Identifier: Apache-2.0
// ReSTIR DI steps 1-3 (docs/rendering.md §4.2): streaming RIS over 8 light candidates from a
// presampled light tile and one BSDF candidate with balance-heuristic MIS, one shadow ray on each
// winner, then temporal reuse of the previous frame's reservoir with confidence-weighted MIS.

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

// Emitters that can hide each other's light in resampling (initialReservoir): directional lights, the
// sky, and the finite ones.
static const uint kDiGroups = 3;

uint emitterGroup(FrameConstants* frame, DiSample s)
{
    return s.light < frame.directionalCount ? 0 : s.light == kDiLightSky ? 1 : 2;
}

// Initial candidates at `r`, drawn from light tile `tile`. Tile entries are independent draws of the
// light-sampling distribution, so a uniform pick among them is a light-sampling candidate. Each
// emitterGroup is resampled apart, each winner takes its shadow ray (step 2), and the visible ones
// are resampled into the result. The target ignores visibility: in a room the sun does not reach,
// it would win nearly every pixel and leave the lamps to rare, heavy samples. `moving`: an instance that
// moved since the previous frame blocks a winner. The final sample cannot tell, as it is visible.
DiReservoir initialReservoir(FrameConstants* frame, DiReceiver r, uint tile, inout Random random, out bool moving)
{
    moving = false;
    DiStream streams[kDiGroups];
    streams[0] = DiStream();
    streams[1] = DiStream();
    streams[2] = DiStream();
    bool bsdfWinner[kDiGroups] = { false, false, false };
    float lightCount = float(kDiLightCandidates);
    float bsdfCount = r.material.roughness < kDiBsdfCandidateMaxRoughness ? 1.0 : 0.0;
    for (uint i = 0; i < kDiLightCandidates; ++i)
    {
        uint entry = min(uint(random.next() * float(kDiTileSize)), kDiTileSize - 1);
        float lightPdf;
        DiSample s = finishLightCandidate(frame, gParams.tiles[tile * kDiTileSize + entry], r.position,
                                          random.next2(), lightPdf);
        if (!(lightPdf > 0.0))
        {
            continue;
        }
        DiEval e = evaluateSample(frame, s, r);
        float target = luminance(e.value);
        float mixture = lightCount * lightPdf + (bsdfCount > 0.0 ? bsdfSamplePdf(frame, s, r, e.direction) : 0.0);
        streams[emitterGroup(frame, s)].add(s, target / mixture, target, 0.0, random.next());
    }
    if (bsdfCount > 0.0)
    {
        float bsdfPdf;
        DiSample s = traceBsdfCandidate(frame, r, float3(random.next(), random.next2()), bsdfPdf);
        if (bsdfPdf > 0.0)
        {
            float target = targetPdf(frame, s, r);
            float mixture = lightCount * lightSamplePdf(frame, s, r.position) + bsdfPdf;
            uint k = emitterGroup(frame, s);
            bsdfWinner[k] = streams[k].add(s, target / mixture, target, 0.0, random.next());
        }
    }
    DiStream visible = DiStream();
    for (uint k = 0; k < kDiGroups; ++k)
    {
        DiReservoir winner = streams[k].finish();
        if (winner.weight <= 0.0)
        {
            continue;
        }
        DiEval e = evaluateSample(frame, winner.sample, r);
        // The BSDF candidate's own ray already tested its visibility.
        bool movingBlocker = false;
        if (bsdfWinner[k] || any(shadowTransmittance(frame, receiverOrigin(r, e.direction), e.direction, e.distance,
                                                     movingBlocker) > 0.0))
        {
            float target = luminance(e.value);
            visible.add(winner.sample, target * winner.weight, target, 0.0, random.next());
        }
        moving = moving || movingBlocker;
    }
    DiReservoir reservoir = visible.finish();
    reservoir.confidence = 1.0;
    return reservoir;
}

// Temporal reuse (step 3): combines `current` with the reprojected history at `previous`.
DiReservoir temporalReuse(FrameConstants* frame, DiReservoir current, DiReceiver r, DiHistory history,
                          float maxConfidence, inout Random random)
{
    DiReceiver previous = unpackSurface(frame.bsdfLuts, history.surface, frame.prevOriginDelta);
    if (!similarSurfaces(r, previous) || history.reservoir.confidence <= 0.0)
    {
        return current;
    }
    DiReservoir old = history.reservoir;
    if (isFinite(frame, old.sample))
    {
        old.sample.point += frame.prevOriginDelta;
    }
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
    if (!r.valid || (frame.flags & kFrameDirectLighting) == 0)
    {
        gParams.reservoirs[index] = emptyReservoir();
        return;
    }
    // One tile per workgroup, re-drawn every frame.
    Random tileRandom = Random(group.xy, frame.frameIndex, kRandomDiTile);
    uint tile = min(uint(tileRandom.next() * float(kDiTileCount)), kDiTileCount - 1);
    Random random = Random(id.xy, frame.frameIndex, kRandomDiCandidates);
    bool moving;
    DiReservoir reservoir = initialReservoir(frame, r, tile, random, moving);
    if (moving)
    {
        markSignal(gParams.emission, id.xy, kSignalDynamic);
    }
    if (gParams.temporal != 0)
    {
        float2 previous = previousUnjitteredPixel(frame, id.xy, gStorageTextures[gParams.motion][id.xy].xy);
        if (all(previous >= 0.0) && all(previous < float2(frame.prevInternalExtent)))
        {
            uint2 p = uint2(previous);
            // Where a moving instance passed within the last frames, a history that found its light
            // occluded would dilute the light uncovered now for kDiMaxConfidence frames: a dark
            // trail behind the shadow. The age comes from earlier frames and the 3x3 neighborhood,
            // not from this sample's own visibility, which would bias penumbrae bright.
            bool dynamic = gParams.dynamic != kNoDynamicAge && gStorageTextures[gParams.dynamic][p].x > 0.0;
            reservoir = temporalReuse(frame, reservoir, r, gParams.history[p.y * frame.prevInternalExtent.x + p.x],
                                      dynamic ? kDiDynamicConfidence : kDiMaxConfidence, random);
        }
    }
    gParams.reservoirs[index] = reservoir;
}
