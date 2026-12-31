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

// The random numbers of draw `j` within a light, from those of its candidate: a shifted lattice.
float2 drawOffset(float2 u, uint j)
{
    return frac(u + float2(float(j) / float(kDiCandidateDraws), 0.5 * float(j & 1)));
}

// The light of a tile's sample `s` at `r` without the BSDF, to choose between draws by: positive wherever
// incidentLight and the surface have some. Up to a factor for a triangle, whose stored normal is not normalized.
float lightProxy(FrameConstants* frame, DiSample s, DiReceiver r)
{
    float3 toLight = s.point - r.position;
    float d2 = max(dot(toLight, toLight), 1e-12);
    float emitted;
    if (s.light >= frame.lightCount)
    {
        emitted = -dot(octahedralAxis(s.normal), toLight);
        emitted = luminance(s.radiance) * ((s.normal & 1u) != 0 ? abs(emitted) : max(emitted, 0.0));
    }
    else if (frame.lights[s.light].type == kLightRect)
    {
        LightRecord light = frame.lights[s.light];
        emitted = luminance(light.color) * light.intensity * max(-dot(light.direction, toLight), 0.0);
    }
    else
    {
        IncidentLight l = incidentLight(frame, s, r.position);
        return luminance(l.radiance) * max(dot(l.direction, r.material.normal), kDiProxyMinCosine);
    }
    return emitted * max(dot(r.material.normal, toLight), kDiProxyMinCosine * sqrt(d2)) / (d2 * d2);
}

// One light candidate at `r` from light tile `tile`, streamed into `stream`. Tile entries are independent draws of
// the light-sampling distribution, so a uniform pick among them is a light-sampling candidate. `lightCount` and
// `bsdfCount`: of all candidates of the pixel, for their MIS weights.
void addLightCandidate(FrameConstants* frame, DiReceiver r, uint tile, float lightCount, float bsdfCount,
                       inout DiStream stream, inout Random random)
{
    // Resampling within resampling (Talbot 2005): the chosen entry stands for its draws with the weight
    // sum / proxy, whatever the proxy is, as long as it is positive wherever the target is. The draws are
    // neighbors in the tile, whose entries are independent: one read of the cache and one random entry
    // serve them all.
    const uint kGroups = kDiTileSize / kDiCandidateDraws;
    DiTileSample* entries =
        &gParams.tiles[tile * kDiTileSize + min(uint(random.next() * float(kGroups)), kGroups - 1) * kDiCandidateDraws];
    float2 u = random.next2();
    float v = random.next(); // Uniform again after each choice, for the next one.
    DiSample chosen = noSample();
    float chosenPdf = 0.0;
    float chosenProxy = 0.0;
    float sum = 0.0;
    for (uint j = 0; j < kDiCandidateDraws; ++j)
    {
        float pdf;
        DiSample s = finishLightCandidate(frame, entries[j], r.position, drawOffset(u, j), pdf);
        if (!(pdf > 0.0))
        {
            continue;
        }
        float proxy = lightProxy(frame, s, r);
        float weight = proxy / pdf;
        sum += weight;
        v *= sum;
        if (v < weight)
        {
            v /= weight;
            chosen = s;
            chosenPdf = pdf;
            chosenProxy = proxy;
        }
        else
        {
            v = (v - weight) / max(sum - weight, 1e-30);
        }
    }
    if (!(chosenProxy > 0.0))
    {
        return;
    }
    IncidentLight light = incidentLight(frame, chosen, r.position);
    float target = luminance(evaluateIncident(frame, chosen, light, r).value);
    float bsdfPdf = bsdfCount > 0.0 ? bsdfSamplePdf(frame, chosen, r, light.direction) : 0.0;
    float mixture = lightCount + bsdfPdf / chosenPdf;
    stream.add(chosen, target * sum / (chosenProxy * mixture), target, 0.0, random.next());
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
    uint groups = young ? kYoungShadowRays : 1;
    const float lightCount = float(groups * kDiLightCandidates * kDiCandidateDraws);
    float bsdfCount = r.material.roughness < kDiBsdfCandidateMaxRoughness ? 1.0 : 0.0;
    // The MIS weights are those of all candidates, so that the sums of the groups add up to the light.
    DiStream stream = DiStream();
    if (bsdfCount > 0.0)
    {
        float bsdfPdf;
        DiSample s = traceBsdfCandidate(frame, r, float3(random.next(), random.next2()), bsdfPdf);
        if (bsdfPdf > 0.0)
        {
            // Its own ray already tested its visibility.
            float target = targetPdf(frame, s, r);
            float mixture = lightCount * lightSamplePdf(frame, s, r.position) + bsdfPdf;
            stream.add(s, target / mixture, target, 0.0, random.next());
        }
    }
    for (uint g = 0; g < groups; ++g)
    {
        DiStream lights = DiStream();
        for (uint i = 0; i < kDiLightCandidates; ++i)
        {
            tile = young ? min(uint(random.next() * float(kDiTileCount)), kDiTileCount - 1) : tile;
            addLightCandidate(frame, r, tile, lightCount, bsdfCount, lights, random);
        }
        DiReservoir winner = lights.finish();
        if (!(winner.weight > 0.0))
        {
            continue;
        }
        DiEval e = evaluateSample(frame, winner.sample, r);
        if (test || young)
        {
            uint hit;
            if (all(receiverTransmittance(frame, r, e.direction, e.distance, hit) <= 0.0))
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
        stream.add(winner.sample, target * winner.weight, target, 0.0, random.next());
    }
    DiReservoir reservoir = stream.finish();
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
    bool young = gParams.directHistory != kNoDirectHistory && (uncovered || !seen || youngHistory(frame, int2(p)));
    bool moving;
    uint blocker;
    bool test = (gParams.reuse & (kDiReuseTemporal | kDiReuseSpatial)) != 0;
    DiReservoir reservoir = initialReservoir(frame, r, tile, young, test, random, moving, blocker);
    if (moving)
    {
        markSignal(gParams.emission, id.xy, kSignalDynamicDirect);
    }
    if (gParams.directHistory != kNoDirectHistory && dynamicEmitter(frame, reservoir.sample))
    {
        float held = luminance(gStorageTextures[gParams.directHistory][p].rgb) * frame.exposureRatio;
        float brought = targetPdf(frame, reservoir.sample, r) * reservoir.weight * frame.exposure;
        if (seen && brought > kBrightened * held * luminance(r.lobes.diffuse))
        {
            markSignal(gParams.emission, id.xy, kSignalBrightened);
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
