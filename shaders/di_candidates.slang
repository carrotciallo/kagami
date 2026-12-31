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

// Where dn_temporal holds fewer frames of direct light than this, a pixel takes kYoungShadowRays times
// the light candidates: nothing has averaged their noise yet, and a lamp that lights up was grainy for a second. They come
// from all tiles: the pixels of a workgroup would share the noise of one, and the filter cannot hide that.
static const float kYoungHistory = 8.0;
static const uint kYoungShadowRays = 4;

// How far the light of a moving emitter must exceed the direct light so far for kSignalBrightened.
static const float kBrightened = 2.0;

// Whether dn_temporal's history of the direct light is short at the previous pixel `p` and around it. The outline
// of a still object is one to two pixels wide and always young, as the jitter shows two surfaces there in turn:
// alone it would cost every workgroup that it crosses the candidates.
bool youngHistory(FrameConstants* frame, int2 p)
{
    static const int2 kAround[5] = { int2(0, 0), int2(-2, 0), int2(2, 0), int2(0, -2), int2(0, 2) };
    uint young = 0;
    for (uint i = 0; i < 5 && (i == 0 || young > 0); ++i)
    {
        int2 q = clamp(p + kAround[i], int2(0), int2(frame.prevInternalExtent) - 1);
        young += gStorageTextures[gParams.directHistory][uint2(q)].a < kYoungHistory ? 1 : 0;
    }
    return young >= 4;
}

// Initial candidates at `r`, drawn from light tile `tile`, or for a `young` pixel from all, and there in
// kYoungShadowRays groups, whose winners each take a shadow ray: what a lamp lights through a gap is otherwise
// all or nothing in a frame. With `test`, the winner of any pixel takes its shadow ray (step 2). Winners that are
// occluded are dropped. `moving`: an instance that moved since the previous frame blocks the first of them, or
// anything blocks an emitter that did. `blocker`: what blocks it.
DiReservoir initialReservoir(FrameConstants* frame, DiReceiver r, uint tile, bool young, bool test, inout Random random,
                             out bool moving, out uint blocker)
{
    moving = false;
    blocker = kInvalidInstance;
    uint groups = young ? extraRays(frame, kYoungShadowRays) : 1;
    bool metal = r.material.metallic > 0.5;
    uint candidates = metal ? kDiMetalLightCandidates : kDiLightCandidates;
    const float lightCount = float(groups * candidates * kDiCandidateDraws);
    uint bsdfCandidates = r.material.roughness < kDiBsdfCandidateMaxRoughness                ? 1
                          : metal && r.material.roughness < kDiBsdfCandidateMaxMetalRoughness ? kDiMetalBsdfCandidates
                                                                                              : 0;
    float bsdfCount = float(bsdfCandidates);
    // The MIS weights are those of all candidates, so that the sums of the groups add up to the light.
    DiStream stream = DiStream();
    float clear = 0.0; // What of the light of the sample chosen so far arrives, where its shadow ray is known.
    for (uint i = 0; i < bsdfCandidates; ++i)
    {
        float bsdfPdf;
        DiSample s = traceBsdfCandidate(frame, r, float3(random.next(), random.next2()), bsdfPdf);
        if (bsdfPdf > 0.0)
        {
            // Its own ray already tested its visibility.
            float target = targetPdf(frame, s, r);
            float mixture = lightCount * lightSamplePdf(frame, s, r.position) + bsdfCount * bsdfPdf;
            stream.add(s, target / mixture, target, 0.0, random.next());
        }
    }
    for (uint g = 0; g < groups; ++g)
    {
        DiStream lights = DiStream();
        for (uint i = 0; i < candidates; ++i)
        {
            tile = young ? min(uint(random.next() * float(kDiTileCount)), kDiTileCount - 1) : tile;
            addLightCandidate(frame, gParams.tiles, r, tile, lightCount, bsdfCount, lights, random);
        }
        DiReservoir winner = lights.finish();
        if (!(winner.weight > 0.0))
        {
            continue;
        }
        DiEval e = evaluateSample(frame, winner.sample, r);
        float arrives = 0.0;
        if (test || young)
        {
            uint hit;
            float3 transmittance = receiverTransmittance(frame, r, e.direction, e.distance, hit);
            // Not through colored glass.
            arrives = all(transmittance == transmittance.x) ? transmittance.x : 0.0;
            if (all(transmittance <= 0.0))
            {
                if (g == 0)
                {
                    blocker = hit;
                    moving = movingInstance(frame, hit) || dynamicEmitter(frame, winner.sample);
                }
                continue;
            }
        }
        float target = luminance(e.value);
        if (stream.add(winner.sample, target * winner.weight, target, 0.0, random.next()))
        {
            clear = arrives;
        }
    }
    DiReservoir reservoir = stream.finish();
    // Reuse goes on with the reservoir; di_reuse alone would only trace the same ray again.
    reservoir.confidence = !test && clear > 0.0 ? -clear : 1.0;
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
        markSignal(gParams.frame, gParams.marks, id.xy, kSignalUncovered);
    }
    bool young = gParams.directHistory != kNoDirectHistory && (uncovered || !seen || youngHistory(frame, int2(p)));
    bool moving;
    uint blocker;
    bool test = (gParams.reuse & (kDiReuseTemporal | kDiReuseSpatial)) != 0;
    DiReservoir reservoir = initialReservoir(frame, r, tile, young, test, random, moving, blocker);
    if (moving)
    {
        markSignal(gParams.frame, gParams.marks, id.xy, kSignalDynamicDirect);
    }
    if (gParams.directHistory != kNoDirectHistory && dynamicEmitter(frame, reservoir.sample))
    {
        float held = luminance(gStorageTextures[gParams.directHistory][p].rgb) * frame.exposureRatio;
        float brought = targetPdf(frame, reservoir.sample, r) * reservoir.weight * frame.exposure;
        if (seen && brought > kBrightened * held * luminance(r.lobes.diffuse))
        {
            markSignal(gParams.frame, gParams.marks, id.xy, kSignalBrightened);
        }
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
    if (reservoir.sample.light == kDiLightNone)
    {
        reservoir.sample.normal = blocker;
    }
    gParams.reservoirs[index] = reservoir;
}
