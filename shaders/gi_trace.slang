// SPDX-License-Identifier: Apache-2.0
// ReSTIR GI initial sample and temporal reuse (docs/rendering.md §5.2). Every pixel traces one
// ray, cosine-distributed or, for a share set by a glossy base lobe's albedo, a visible-normal
// reflection of that lobe; the hit's radiance towards the pixel is one NEE sample plus
// vertexIndirect, with no emission (ReSTIR DI owns the emitters, §4.1). A miss is shaded here directly and
// written to `indirect`; only hits become reservoir samples. The previous frame's reservoir at the
// reprojected pixel is then combined with confidence-weighted MIS (c <= 30), as in ReSTIR DI,
// and a boiling filter drops reservoirs far above the rest of their subgroup.
// The sparse entry points (§5.2.1) run the same estimator on one pixel per cell.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";
import "common/bsdf.slang";
import "common/gbuffer.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/path.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/restir_gi.slang";
import "common/sampling.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<GiTraceParams> gParams;
[[vk::push_constant]] ConstantBuffer<GiSparseParams> gSparse;

static const float kGiTextureLod = 2.0;
static const uint kGlassGroupSize = 64; // gi_trace_glass threads per group (GiTraceParams::glassArgs).
// Boiling filter (ReSTIR GI, Ouyang et al. 2021): a reservoir whose contribution exceeds
// kBoilingRatio times the mean of the other reservoirs in its subgroup, and kBoilingMinExposed in
// exposed luminance, is dropped. Temporal reuse otherwise hands one extreme sample on for 20–30
// frames: on the clearcoat view a reservoir 1000 times its neighbors' kept a 3-pixel firefly
// through the denoiser, whose clamp floor follows the history it feeds.
static const float kBoilingRatio = 256.0;
static const float kBoilingMinExposed = 4.0;

// The initial reservoir at `r`: one candidate whose area-measure pdf is the mixture pdf times G.
// A miss returns its environment light in `missed` instead. `moving`: the ray hit an instance that
// moved since the previous frame. The opaque kernel stops at a dielectric hit and sets `deferred`:
// gi_trace_glass traces the same ray again (same random sequence) and follows it.
GiReservoir initialReservoir<let kGlass : bool>(FrameConstants* frame, DiReceiver r, inout Random random,
                                                out GiMissSample missed, out bool moving, out bool deferred)
{
    missed = noMiss();
    moving = false;
    deferred = false;
    GiReservoir s = emptyGiReservoir();
    s.confidence = 1.0;
    // A thin diffuse transmitter sends a share of its rays out through its back (§3.1).
    float back = diffuseTransmissionShare(r.lobes);
    float3 n = r.material.normal;
    // A base GGX lobe too rough for spec_trace takes its light from this sample (§5.3), so it gets
    // a share of visible-normal samples.
    BsdfLobes gi = indirectLobes(r);
    float pGlossy = glossyShare(r, gi);
    // Draws only where a choice exists, so other materials keep their random sequence.
    bool specular = pGlossy > 0.0 && random.next() < pGlossy;
    bool behind = !specular && back > 0.0 && random.next() < back;
    float3 direction;
    if (specular)
    {
        direction = reflect(-r.v, sampleBaseNormal(gi, n, r.v, random.next2()));
    }
    else
    {
        direction = behind ? sampleDiffuseDirection(-n, -r.geometric, random.next2())
                           : sampleDiffuseDirection(n, r.geometric, random.next2());
    }
    float nl = dot(direction, n);
    float cosinePdf = (behind ? back * max(-nl, kBsdfMinCos) + (1.0 - back) * max(nl, 0.0)
                              : (1.0 - back) * max(nl, kBsdfMinCos) + back * max(-nl, 0.0)) /
                      kPi;
    // One-sample MIS over both strategies (Veach 1997): the mixture pdf of `direction`.
    float pdf = (1.0 - pGlossy) * cosinePdf + pGlossy * baseReflectionPdf(gi, n, r.v, direction);
    if (pdf <= 0.0 || (!behind && dot(direction, r.geometric) <= 0.0))
    {
        return s;
    }
    PathVertex x;
    if (!traceVertex(frame, receiverOrigin(r, direction), direction, kGiTextureLod, kRayMaskAll, x))
    {
        missed.direction = direction;
        missed.incident = fogAlong(frame, r.position, direction, kSkyDistance, missRadiance(frame, direction)) / pdf;
        return s;
    }
    if (!kGlass && x.lobes.dielectric > 0.0)
    {
        deferred = true;
        return s;
    }
    moving = movingInstance(frame, x.instance);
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
        radiance += throughput * (vertexDirect(frame, x, random, true) +
                                  vertexIndirect(frame, x, kGiTextureLod, 0.0, random, true));
    }
    s.radiance = packRgb9e5(radiance);
    float g = geometryTerm(s, r);
    s.weight = g > 0.0 && giTarget(s, r) > 0.0 ? 1.0 / (pdf * g) : 0.0;
    s.weight = select(s.weight > 0.0 && !isinf(s.weight), s.weight, 0.0);
    return s;
}

// Temporal reuse: combines `current` with the previous frame's reservoir `old`, resampled for
// receiver `previous`. With `bounded` (sparse rates, whose receiver moves within its cell every
// frame) shifts whose Jacobian leaves [1/10, 10] are rejected, as in spatial reuse. At full rate
// the receiver moves by a jitter step, so the ratio leaves that range only for hits millimetres
// from it, in corners, and rejecting those biased the seam pixels bright (+14 % to +20 % at
// Mirror-0's ceiling seams, #184, §5.2). `contribution` is the result's W · p̂ at `r`.
GiReservoir temporalReuse(FrameConstants* frame, GiReservoir current, DiReceiver r, GiReservoir old,
                          DiReceiver previous, bool bounded, inout Random random, out float contribution)
{
    contribution = current.weight * giTarget(current, r);
    if (!similarSurfaces(r, previous) || old.confidence <= 0.0)
    {
        return current;
    }
    old.position += frame.prevOriginDelta;
    if (bounded && old.weight > 0.0 && !jacobianInRange(old, previous, r))
    {
        return current;
    }
    float cCurrent = current.confidence;
    float maxConfidence = lerp(kGiMaxConfidence, kGiGlossyMaxConfidence, glossyShare(r, indirectLobes(r)));
    float cOld = min(old.confidence, max(maxConfidence - cCurrent, 0.0));
    float currentHere = current.weight > 0.0 ? contribution / current.weight : giTarget(current, r);
    float currentThere = !bounded || jacobianInRange(current, r, previous) ? giTarget(current, previous) : 0.0;
    float oldHere = giTarget(old, r);
    float oldThere = giTarget(old, previous);
    float mCurrent = cCurrent * currentHere / max(cCurrent * currentHere + cOld * currentThere, 1e-30);
    float mOld = cOld * oldThere / max(cCurrent * oldHere + cOld * oldThere, 1e-30);

    GiStream stream = GiStream();
    stream.add(current, mCurrent * currentHere * current.weight, currentHere, cCurrent, random.next());
    stream.add(old, mOld * oldHere * old.weight, oldHere, cOld, random.next());
    GiReservoir result = stream.finish();
    contribution = result.weight > 0.0 ? stream.weightSum : 0.0;
    return result;
}

// `s` unchanged, or empty when it boils against the rest of its subgroup; `c` is its W · p̂.
// A subgroup reduction, not groupshared memory: on RADV the group's LDS allocation cost gi_trace
// 0.23 ms (A4), as its ray queries keep their traversal stacks there.
GiReservoir suppressBoiling(FrameConstants* frame, GiReservoir s, float c)
{
    float n = float(WaveActiveCountBits(true)) - 1.0;
    float others = WaveActiveSum(c) - c;
    bool boils = n > 0.0 && c > kBoilingRatio * others / n && c * frame.exposure > kBoilingMinExposed;
    return boils ? emptyGiReservoir() : s;
}

// Appends `at` (a pixel or a sparse cell) to the gi_trace_glass queue, adding a dispatch group
// for every kGlassGroupSize entries.
void enqueueGlass(uint* args, uint* queue, uint2 at)
{
    uint slot;
    InterlockedAdd(queue[0], 1u, slot);
    if (slot % kGlassGroupSize == 0)
    {
        InterlockedAdd(args[0], 1u);
    }
    queue[1 + slot] = at.x | (at.y << 16);
}

// Full rate. The opaque kernel runs on every pixel and queues those whose ray hits a dielectric;
// gi_trace_glass runs the glass kernel on the queue alone, so only they pay its registers (§5.2).
void giTrace<let kGlass : bool>(uint2 pixel)
{
    FrameConstants* frame = gParams.frame;
    uint index = pixel.y * frame.extent.x + pixel.x;
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, pixel));
    if (!r.valid || (frame.flags & kFrameIndirectLighting) == 0)
    {
        gParams.reservoirs[index] = emptyGiReservoir();
        return;
    }
    Random random = Random(pixel, frame.frameIndex, 7);
    GiMissSample miss;
    bool moving;
    bool deferred;
    GiReservoir reservoir = initialReservoir<kGlass>(frame, r, random, miss, moving, deferred);
    if (deferred)
    {
        enqueueGlass(gParams.glassArgs, gParams.glassQueue, pixel);
        return;
    }
    if (moving)
    {
        markDynamic(gParams.signals, pixel);
    }
    BsdfValue missed = evaluateMiss(miss, r);
    addDiffuse(gParams.signals, pixel, missed.diffuse, kMaxHitDistance, frame.exposure);
    addSpecular(gParams.signals, pixel, missed.specular, kMaxHitDistance, frame.exposure);
    float contribution = -1.0; // W · p̂ of `reservoir` once set
    if (gParams.temporal != 0)
    {
        float2 previous = previousUnjitteredPixel(frame, pixel, gStorageTextures[gParams.motion][pixel].xy);
        if (all(previous >= 0.0) && all(previous < float2(frame.prevInternalExtent)))
        {
            uint p = uint(previous.y) * frame.prevInternalExtent.x + uint(previous.x);
            DiReceiver there = unpackSurface(frame.bsdfLuts, gParams.surfaces[p].surface, frame.prevOriginDelta);
            reservoir = temporalReuse(frame, reservoir, r, gParams.history[p], there, false, random, contribution);
        }
    }
    if (contribution < 0.0)
    {
        contribution = reservoir.weight * giTarget(reservoir, r);
    }
    gParams.reservoirs[index] = suppressBoiling(frame, reservoir, contribution);
}

// Sparse rates (§5.2.1): the same estimator at one receiver per cell of `p.block` pixels. A miss
// is kept for gi_upsample instead of being shaded here, and temporal reuse reads the previous
// frame's reservoir of the cell the receiver reprojects into, resampled for that cell's receiver.
void giTraceSparse<let kGlass : bool>(uint2 cell)
{
    FrameConstants* frame = gSparse.frame;
    uint2 cells = sparseCells(frame.extent, gSparse.block);
    uint index = cell.y * cells.x + cell.x;
    uint2 pixel = sparsePixel(cell, gSparse.block, gSparse.phase, frame.extent);
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gSparse.gbuffer, pixel));
    if (!r.valid || (frame.flags & kFrameIndirectLighting) == 0)
    {
        gSparse.reservoirs[index] = emptyGiReservoir();
        gSparse.misses[index] = packMiss(noMiss());
        return;
    }
    Random random = Random(pixel, frame.frameIndex, 7);
    GiMissSample miss;
    bool moving;
    bool deferred;
    GiReservoir reservoir = initialReservoir<kGlass>(frame, r, random, miss, moving, deferred);
    if (deferred)
    {
        enqueueGlass(gSparse.glassArgs, gSparse.glassQueue, cell);
        return;
    }
    if (moving)
    {
        markDynamic(gSparse.signals, pixel);
    }
    gSparse.misses[index] = packMiss(miss);
    float contribution = -1.0; // W · p̂ of `reservoir` once set
    if (gSparse.temporal != 0)
    {
        float2 previous = previousUnjitteredPixel(frame, pixel, gStorageTextures[gSparse.motion][pixel].xy);
        if (all(previous >= 0.0) && all(previous < float2(frame.prevInternalExtent)))
        {
            uint2 cell = uint2(previous) / gSparse.block;
            uint2 at = sparsePixel(cell, gSparse.block, gSparse.prevPhase, frame.prevInternalExtent);
            uint c = cell.y * sparseCells(frame.prevInternalExtent, gSparse.block).x + cell.x;
            uint surface = at.y * frame.prevInternalExtent.x + at.x;
            DiReceiver there = unpackSurface(frame.bsdfLuts, gSparse.surfaces[surface].surface, frame.prevOriginDelta);
            reservoir = temporalReuse(frame, reservoir, r, gSparse.history[c], there, true, random, contribution);
        }
    }
    if (contribution < 0.0)
    {
        contribution = reservoir.weight * giTarget(reservoir, r);
    }
    gSparse.reservoirs[index] = suppressBoiling(frame, reservoir, contribution);
}

// Keep interface tracing out of the opaque kernel's register footprint and its SPIR-V (§3.1, §12).
// `kGlass` has to be a compile-time value: with a runtime bool the opaque module kept the
// interface loop's ray queries, and RADV reserves LDS for each one before removing dead code.
[shader("compute")]
[numthreads(8, 4, 1)]
void giTraceMain(uint3 id : SV_DispatchThreadID)
{
    if (all(id.xy < gParams.frame.extent))
    {
        giTrace<false>(id.xy);
    }
}

[shader("compute")]
[numthreads(kGlassGroupSize, 1, 1)]
void giTraceGlassMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x < gParams.glassQueue[0])
    {
        uint packed = gParams.glassQueue[1 + id.x];
        giTrace<true>(uint2(packed & 0xFFFFu, packed >> 16));
    }
}

[shader("compute")]
[numthreads(8, 4, 1)]
void giTraceSparseMain(uint3 id : SV_DispatchThreadID)
{
    if (all(id.xy < sparseCells(gSparse.frame.extent, gSparse.block)))
    {
        giTraceSparse<false>(id.xy);
    }
}

[shader("compute")]
[numthreads(kGlassGroupSize, 1, 1)]
void giTraceSparseGlassMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x < gSparse.glassQueue[0])
    {
        uint packed = gSparse.glassQueue[1 + id.x];
        giTraceSparse<true>(uint2(packed & 0xFFFFu, packed >> 16));
    }
}
