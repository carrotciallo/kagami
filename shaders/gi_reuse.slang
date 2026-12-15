// SPDX-License-Identifier: Apache-2.0
// ReSTIR GI spatial reuse and shading (docs/rendering.md §5.2): one spatial pass over 1 neighbor
// in a 24 px disk with confidence-weighted pairwise MIS, neighbors whose reconnection Jacobian
// leaves [1/10, 10] rejected; then gi_shade's final visibility ray from the pixel to the selected
// hit, so reuse cannot carry light through thin walls. The diffuse lobe, and the specular lobe of
// pixels at or above the §5.3 roughness cutoff, are added to `indirect`. At full rate the pixel's
// own temporal reservoir, not the spatial result, is kept for the next frame's temporal reuse. At
// sparse rates (§5.2.1) the reuse runs per cell and gi_upsample shades every pixel from the cells
// around it.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/gbuffer.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/lighting.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/restir_gi.slang";
import "common/sampling.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<GiReuseParams> gParams;
[[vk::push_constant]] ConstantBuffer<GiSparseParams> gSparse;

static const float kGoldenAngle = 2.39996323;

// Whether the sample's hit is visible from `r`. Both ends are offset off their surfaces: a sample
// millimetres from the receiver, which the cos / d^2 of the target favours in corners, is
// otherwise occluded by the surface it lies on.
// `movingBlocker`: an instance that moved since the previous frame hides it.
bool visibleFrom(FrameConstants* frame, DiReceiver r, GiReservoir s, out bool movingBlocker)
{
    movingBlocker = false;
    float3 origin = receiverOrigin(r, s.position - r.position);
    float3 toHit = offsetRayOrigin(s.position, unpackOctahedral(s.normal)) - origin;
    float distance = length(toHit);
    if (distance <= 0.0)
    {
        return false;
    }
    uint blocker = segmentBlocker(frame, origin, toHit / distance, distance, kRayMaskAll);
    movingBlocker = movingInstance(frame, blocker);
    return blocker == kInvalidInstance;
}

bool visibleFrom(FrameConstants* frame, DiReceiver r, GiReservoir s)
{
    bool movingBlocker;
    return visibleFrom(frame, r, s, movingBlocker);
}

// The sample as seen from `r`, through the fog between them (misses carry theirs from gi_trace).
GiReservoir fogged(FrameConstants* frame, GiReservoir s, DiReceiver r)
{
    s.radiance = packRgb9e5(fogBetween(frame, r.position, s.position, unpackRgb9e5(s.radiance)));
    return s;
}

// The target of `s` at `r` if `from` could have produced it there, else 0.

float shiftedTarget(GiReservoir s, DiReceiver from, DiReceiver r)
{
    return jacobianInRange(s, from, r) ? giTarget(s, r) : 0.0;
}

// Spatial reuse at `pixel`, over `reservoirs` of a full-rate frame or, with `kSparse`, of cells of
// `block` pixels (§5.2.1). A sparse neighbor is the cell under the disk offset, resampled for that
// cell's receiver pixel at `phase`.
GiReservoir spatialReuse<let kSparse : bool>(FrameConstants* frame, GBufferSlots gbuffer,
                                            GiReservoir* reservoirs, uint2 block, uint phase, uint2 pixel,
                                            GiReservoir canonical, DiReceiver r, inout Random random)
{
    uint2 cells = kSparse ? sparseCells(frame.extent, block) : frame.extent;
    uint2 own = kSparse ? pixel / block : pixel;
    uint2 neighbors[kGiSpatialNeighbors];
    uint count = 0;
    float total = canonical.confidence;
    float rotation = random.next() * 2.0 * kPi;
    uint tries = kSparse ? kGiSpatialNeighbors : kGiSpatialTries;
    for (uint k = 0; k < tries && count < kGiSpatialNeighbors; ++k)
    {
        float radius = kGiSpatialRadius * sqrt((float(count) + random.next()) / float(kGiSpatialNeighbors));
        float angle = rotation + float(k) * kGoldenAngle;
        int2 p = int2(pixel) + int2(round(radius * float2(cos(angle), sin(angle))));
        if (any(p < 0) || any(p >= int2(frame.extent)))
        {
            continue;
        }
        uint2 cell = kSparse ? uint2(p) / block : uint2(p);
        if (all(cell == own))
        {
            continue;
        }
        GiReservoir n = reservoirs[cell.y * cells.x + cell.x];
        if (n.confidence <= 0.0)
        {
            continue;
        }
        uint2 at = kSparse ? sparsePixel(cell, block, phase, frame.extent) : cell;
        DiReceiver there = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gbuffer, at));
        if (!similarSurfaces(r, there))
        {
            continue;
        }
        neighbors[count++] = cell;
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
        GiReservoir n = reservoirs[neighbors[i].y * cells.x + neighbors[i].x];
        uint2 at = kSparse ? sparsePixel(neighbors[i], block, phase, frame.extent) : neighbors[i];
        DiReceiver there = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gbuffer, at));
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
[numthreads(8, 4, 1)]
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
    GiReservoir own = gParams.reservoirs[index];
    GiReservoir reservoir = spatialReuse<false>(frame, gParams.gbuffer, gParams.reservoirs, uint2(1), 0,
                                                id.xy, own, r, random);
    BsdfValue value = evaluateGi(fogged(frame, reservoir, r), r);
    bool moving = false;
    bool visible = reservoir.weight > 0.0 && any(value.diffuse + value.specular > 0.0) &&
                   visibleFrom(frame, r, reservoir, moving);
    if (moving)
    {
        markDynamic(gParams.signals, id.xy);
    }
    if (visible)
    {
        float distance = length(reservoir.position - r.position);
        addDiffuse(gParams.signals, id.xy, value.diffuse * reservoir.weight, distance, frame.exposure);
        addSpecular(gParams.signals, id.xy, value.specular * reservoir.weight, distance, frame.exposure);
    }
    else if (all(reservoir.position == own.position))
    {
        // The pixel's own sample is occluded here: keep the confidence but not the sample.
        float c = own.confidence;
        own = emptyGiReservoir();
        own.confidence = c;
    }
    // The history keeps the pixel's own temporal reservoir, not the spatial result. Fed back, a
    // reused sample hops to another pixel every frame, and along creases, where the hit is
    // centimetres away and G changes fastest between neighbors, those chains pile up into
    // fireflies that no amount of accumulation averages out.
    gParams.history[index] = own;
}

// --- Sparse rates (§5.2.1) ---

// Spatial reuse and the visibility ray at each cell's receiver. Nothing is shaded here: the
// selected sample, emptied when occluded there, goes to the history, which gi_upsample spreads
// over the cell's pixels and the next frame's gi_trace reuses.
[shader("compute")]
[numthreads(8, 4, 1)]
void giReuseSparseMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gSparse.frame;
    uint2 cells = sparseCells(frame.extent, gSparse.block);
    if (any(id.xy >= cells))
    {
        return;
    }
    uint index = id.y * cells.x + id.x;
    uint2 pixel = sparsePixel(id.xy, gSparse.block, gSparse.phase, frame.extent);
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gSparse.gbuffer, pixel));
    if (!r.valid || (frame.flags & kFrameIndirectLighting) == 0)
    {
        gSparse.history[index] = emptyGiReservoir();
        return;
    }
    Random random = Random(pixel, frame.frameIndex, 9);
    GiReservoir reservoir = spatialReuse<true>(frame, gSparse.gbuffer, gSparse.reservoirs, gSparse.block,
                                               gSparse.phase, pixel, gSparse.reservoirs[index], r, random);
    BsdfValue value = evaluateGi(reservoir, r);
    bool lit = reservoir.weight > 0.0 && any(value.diffuse + value.specular > 0.0);
    if (!(lit && visibleFrom(frame, r, reservoir)))
    {
        // Occluded here: keep the confidence but not the sample, as giReuseMain does.
        float c = reservoir.confidence;
        reservoir = emptyGiReservoir();
        reservoir.confidence = c;
    }
    gSparse.history[index] = reservoir;
}

// Weight of a cell whose receiver fails the §4.2 similarity test against this pixel: it still
// lights the pixel when no similar cell is near (thin features), but never mixes in otherwise.
static const float kGiDissimilarWeight = 1e-3;

// Indirect lighting of every pixel from the cells around it (§5.2.1): its own cell and the three
// nearest across the pixel's side of it (2 x 2 blocks), or the cells left or right, above and
// below (2 x 1, whose receivers are this pixel's direct neighbors). Each cell's selected sample is
// reconnected at this pixel, within the §5.2 Jacobian bound and with its receiver's visibility,
// and its miss is reflected here; the cells are averaged with weight 1 / (1 + d^2) over the pixel
// distance d to their receiver, times kGiDissimilarWeight unless the surfaces are similar.
[shader("compute")]
[numthreads(8, 8, 1)]
void giUpsampleMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gSparse.frame;
    if (any(id.xy >= frame.extent) || (frame.flags & kFrameIndirectLighting) == 0)
    {
        return;
    }
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gSparse.gbuffer, id.xy));
    if (!r.valid)
    {
        return;
    }
    uint2 cells = sparseCells(frame.extent, gSparse.block);
    int2 own = int2(id.xy / gSparse.block);
    int side = (id.x & 1u) != 0 ? 1 : -1;
    int2 offsets[4];
    offsets[0] = int2(0, 0);
    offsets[1] = int2(side, 0);
    if (gSparse.block.y == 1u)
    {
        offsets[2] = int2(0, -1);
        offsets[3] = int2(0, 1);
    }
    else
    {
        int down = (id.y & 1u) != 0 ? 1 : -1;
        offsets[2] = int2(0, down);
        offsets[3] = int2(side, down);
    }
    float depth = length(r.position);
    float3 diffuse = float3(0.0);
    float3 specular = float3(0.0);
    float weights = 0.0;
    float strongest = 0.0;
    float distance = kMaxHitDistance;
    for (uint k = 0; k < 4; ++k)
    {
        int2 cell = own + offsets[k];
        if (any(cell < 0) || any(cell >= int2(cells)))
        {
            continue;
        }
        uint2 at = sparsePixel(uint2(cell), gSparse.block, gSparse.phase, frame.extent);
        float4 position = gStorageTextures[gSparse.gbuffer.position][at];
        if (position.w <= 0.0)
        {
            continue;
        }
        float3 there = position.xyz * (1.0 - kGBufferPullback);
        float3 normal = gStorageTextures[gSparse.gbuffer.normal][at].xyz;
        float2 d = float2(at) - float2(id.xy);
        bool similar = abs(length(there) - depth) < kDiDepthThreshold * depth &&
                       dot(r.material.normal, normal) > kDiNormalThreshold;
        float w = (similar ? 1.0 : kGiDissimilarWeight) / (1.0 + dot(d, d));
        weights += w;
        uint c = uint(cell.y) * cells.x + uint(cell.x);
        GiReservoir s = gSparse.history[c];
        if (s.weight > 0.0 && jacobianInRangeAt(s, there, r.position))
        {
            BsdfValue v = evaluateGi(fogged(frame, s, r), r);
            float sw = w * s.weight;
            float3 add = (v.diffuse + v.specular) * sw;
            diffuse += v.diffuse * sw;
            specular += v.specular * sw;
            if (luminance(add) > strongest)
            {
                strongest = luminance(add);
                distance = length(s.position - r.position);
            }
        }
        GiMissSample miss = unpackMiss(gSparse.misses[c]);
        if (dot(miss.direction, r.geometric) > 0.0 || transmitsDiffuse(r.lobes))
        {
            BsdfValue v = evaluateMiss(miss, r);
            diffuse += v.diffuse * w;
            specular += v.specular * w;
            if (luminance((v.diffuse + v.specular) * w) > strongest)
            {
                strongest = luminance((v.diffuse + v.specular) * w);
                distance = kMaxHitDistance;
            }
        }
    }
    if (weights > 0.0)
    {
        addDiffuse(gSparse.signals, id.xy, diffuse / weights, distance, frame.exposure);
        addSpecular(gSparse.signals, id.xy, specular / weights, distance, frame.exposure);
    }
}
