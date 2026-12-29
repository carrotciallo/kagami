// SPDX-License-Identifier: Apache-2.0
// ReSTIR DI steps 4-5 (docs/rendering.md §4.2): one spatial pass over 2 neighbors in a 30 px disk
// with confidence-weighted, visibility-aware pairwise MIS, then one shadow ray on the result.
// The directional lights and the sky are then sampled apart from the reservoirs, with a shadow ray each,
// and the reservoir is kept with its surface for the next frame's temporal reuse.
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
import "common/bsdf.slang";
import "common/environment.slang";
import "common/color.slang";
import "common/gbuffer.slang";
import "common/geometry.slang";
import "common/lighting.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/indirect.slang";
import "common/mirror_lights.slang";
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
        if (n.confidence <= 0.0 || !similarSurfaces(frame, r, receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, uint2(p)))))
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

// Adds the light of sample `s`, `e` seen through `weight` (transmittance over pdf), to the signals.
// Returns the part for the direct signal, which has one writer.
float3 shadeDirect(FrameConstants* frame, uint2 pixel, DiReceiver r, DiEval e, float3 weight)
{
    float3 direct = float3(0.0);
    if (any(r.material.subsurfaceRadius > 0.0))
    {
        // The subsurface pass replaces the diffuse signal, direct light included.
        addDiffuse(gParams.signals, pixel, e.diffuse * weight, e.distance, frame.exposure);
    }
    else
    {
        direct += e.diffuse * weight;
    }
    if (roughSpecular(r))
    {
        direct += e.specular * weight;
    }
    else
    {
        // A smooth lobe's direct highlight moves with the reflection: it stays with it.
        addSpecular(gParams.signals, pixel, e.specular * weight, e.distance, frame.exposure);
    }
    return direct;
}

// What the pixels of a group found with their first shadow rays: for which lights (a bit of 1 << 2 i each, as in
// shadowCode) some pixel is lit, and some is dark in a penumbra too wide for dn_temporal to pass on raw.
groupshared uint gLit;
groupshared uint gPenumbra;

// Shadow rays per light in a penumbra.
static const uint kPenumbraRays = 4;

// Compare the same ray that just reached the light against an actual triangle that cast
// the previous shadow. A different random direction through a static penumbra is not evidence.
bool wasBlocked(FrameConstants* frame, DiShadowHit previous, uint blocker, float3 origin, float4 ray)
{
    InstanceRecord instance = frame.instances[blocker];
    MeshRecord mesh = frame.meshes[instance.mesh];
    static_assert(kBlasLods == 4, "a shadow witness packs the BLAS LOD into two bits");
    uint lod = previous.primitive >> 30;
    uint primitive = previous.primitive & 0x3FFFFFFFu;
    if (previous.mesh != instance.mesh || primitive >= mesh.blasTriangleCounts[lod])
    {
        return false;
    }
    uint3 indices = primitiveIndices(mesh, lod, primitive);
    float3 p0 = transformPoint(instance.prevObjectToWorld, previousPosition(mesh, indices.x));
    float3 p1 = transformPoint(instance.prevObjectToWorld, previousPosition(mesh, indices.y));
    float3 p2 = transformPoint(instance.prevObjectToWorld, previousPosition(mesh, indices.z));
    float3 n = cross(p1 - p0, p2 - p0);
    float t = dot(n, p0 - origin) / dot(n, ray.xyz);
    if (!(t > 0.0 && t < ray.w))
    {
        return false;
    }
    float3 bary = rayBarycentrics(origin, ray.xyz, p0, p1, p2, float3(-1.0));
    MaterialRecord material = frame.materials[instance.material];
    bool masked = (material.flags & kMaterialAlphaModeMask) == kAlphaModeMask;
    float2 uv = mesh.vertices[indices.x].uv * bary.x + mesh.vertices[indices.y].uv * bary.y +
                mesh.vertices[indices.z].uv * bary.z;
    return all(bary >= 0.0) &&
           (!masked || baseColorAlpha(material, uv, float2(0.0), float2(0.0), 0.0) >= alphaCutoff(material));
}

// One sample of directional light `i`, or of a light that flat mirrors reflect here
// (common/mirror_lights.slang), with its shadow ray. Directions follow the luminance of the disk, and each
// brings the light of the whole disk: outside the penumbra one sample is exact. Weighing uniform directions
// by the limb darkening instead left 20 % of noise on every sunlit surface. What is lost is the slight
// difference of the darkening between the channels, within the penumbra. `shadow` is its shadowCode, `reached`
// whether any light came.
float3 sampleDirectional(FrameConstants* frame, uint2 pixel, DiReceiver r, uint i, float2 u,
                         out uint2 hit, out uint shadow, out bool reached)
{
    shadow = 0;
    reached = false;
    hit = uint2(kInvalidInstance, 0);
    float pixelSize = pixelSizeAt(frame, float2(pixel), r.position);
    bool mirrored = i >= frame.directionalCount;
    uint mirrorLight = mirrored ? i - frame.directionalCount : kNoMirrorLight;
    LightRecord light = mirrored ? mirroredLight(frame, frame.mirrorLights[mirrorLight]) : frame.lights[i];
    u.x = diskImportance(u.x);
    LightSample ls = sampleLight(light, r.position, u);
    // The toon passes shade their key light, and a surface needs diffuse transmission to take light
    // from behind, as in evaluateSample.
    if ((r.toon && i == frame.toonKey) || (dot(ls.direction, r.geometric) <= 0.0 && !transmitsDiffuse(r.lobes)))
    {
        return float3(0.0);
    }
    BsdfValue f = evaluateLobes(directLobes(r), r.material.normal, r.v, ls.direction);
    DiEval e;
    e.direction = ls.direction;
    e.distance = ls.distance;
    e.diffuse = f.diffuse * light.color * light.intensity;
    e.specular = f.specular * light.color * light.intensity;
    e.value = e.diffuse + e.specular;
    if (all(e.value <= 0.0))
    {
        return float3(0.0);
    }
    // Light that grazes the surface is on both sides of it at random, and too faint to show an edge.
    bool grazing = abs(dot(ls.direction, r.geometric)) < 0.05;
    if (mirrored)
    {
        float total;
        if (!reachesMirrorLight(frame, frame.mirrorLights[mirrorLight], r.position, ls.direction, 0.0, e.distance,
                                total))
        {
            // Beside the image in the mirror, whose outline throws a penumbra like a blocker there.
            shadow = grazing ? 0 : shadowCode(i, 2.0 * light.radius * total / pixelSize);
            return float3(0.0);
        }
        e.distance *= 0.999;
    }
    uint blocker;
    float blockerDistance;
    uint primitive;
    float3 origin = receiverOrigin(r, e.direction);
    float4 ray = rayToEnd(origin, r.position, e.direction, e.distance);
    float3 transmittance = shadowTransmittance(frame, origin, ray.xyz, ray.w, mirrorLight,
                                               blocker, blockerDistance, primitive);
    bool moving = movingInstance(frame, blocker);
    shadow = blockerDistance >= 0.0 && !grazing ? shadowCode(i, 2.0 * light.radius * blockerDistance / pixelSize) : 0;
    reached = any(transmittance > 0.0);
    // A shadow that a mover or a turning light casts is dynamic where the light came before. What still
    // instances hid then and now does not change, however much moves elsewhere: marking all of it shook
    // walls that only a lamp lights. Behind mirrors, formerMirrorLights tells where the light came.
    if (!mirrored && !grazing && blocker != kInvalidInstance && primitive <= 0x3FFFFFFFu)
    {
        hit = uint2(blocker, primitive);
    }
    bool dynamic = reached ? light.changed != 0 : moving;
    if (!reached && !mirrored && (moving || light.changed != 0))
    {
        light.direction = light.tangent;
        float3 before = sampleLight(light, r.position, u).direction;
        float3 origin = receiverOrigin(r, before);
        dynamic = segmentClear(frame, origin, before, e.distance, kTlasMaskStill);
    }
    if (dynamic)
    {
        markSignal(gParams.signals.emission, pixel, kSignalDynamicDirect);
    }
    return shadeDirect(frame, pixel, r, e, transmittance);
}

// The directional lights and those that mirrors reflect, for `active` pixels: one sample each. They are few, and
// each is small in the sky. In a penumbra that is several pixels wide, one ray per frame is noise of 0 or 1 that
// the denoiser cannot hide while the edge moves: groups that hold both sides of one take kPenumbraRays there. The
// choice hangs on 64 pixels, so that it hardly depends on a pixel's own first ray. `shadows` gets the shadowCodes.
// All pixels of the group must call it: it has barriers.
float3 shadeDirectional(FrameConstants* frame, uint2 pixel, bool first, bool active, DiReceiver r,
                        inout Random random, out uint2 evidence, out uint reachedMask, out uint shadows)
{
    float3 direct = float3(0.0);
    float3 single[kShadowLights] = {};
    float2 offset[kShadowLights] = {};
    shadows = 0;
    evidence = uint2(kInvalidInstance, 0);
    reachedMask = 0;
    if (first)
    {
        gLit = 0;
        gPenumbra = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    uint count = active ? frame.directionalCount + frame.mirrorLightCount : 0;
    // The rays after the first need the signal that has one writer (shadeDirect).
    bool more = active && roughSpecular(r) && all(r.material.subsurfaceRadius <= 0.0);
    // One loop, as each shadow ray query of the source is a traversal of its own on the GPU.
    [loop]
    for (uint round = 0; round < 2; ++round)
    {
        uint wide = 0;
        if (round == 1)
        {
            GroupMemoryBarrierWithGroupSync();
            wide = more ? gLit & gPenumbra : 0;
            count = wide != 0 ? min(count, kShadowLights) * (kPenumbraRays - 1) : 0;
        }
        [loop]
        for (uint k = 0; k < count; ++k)
        {
            uint i = round == 0 ? k : k / (kPenumbraRays - 1);
            uint ray = round == 0 ? 0 : k % (kPenumbraRays - 1) + 1;
            if (round == 1 && (wide & (1u << (2 * i))) == 0)
            {
                continue;
            }
            float2 u = round == 0 ? random.next2() : frac(offset[i] + float(ray) * float2(0.7548777, 0.5698403));
            uint shadow;
            bool reached;
            uint2 hit;
            float3 light = sampleDirectional(frame, pixel, r, i, u, hit, shadow, reached);
            if (i < kShadowLights && hit.x != kInvalidInstance && evidence.x == kInvalidInstance)
            {
                evidence = uint2((i << 24) | hit.x, hit.y);
            }
            shadows |= shadow;
            if (round == 1)
            {
                direct += (light - single[i]) / float(kPenumbraRays);
                continue;
            }
            direct += light;
            if (i < kShadowLights)
            {
                reachedMask |= reached ? 1u << i : 0;
                single[i] = light;
                offset[i] = u;
                uint code = shadow >> (2 * i);
                InterlockedOr(gLit, reached ? 1u << (2 * i) : 0);
                InterlockedOr(gPenumbra, code == 1 || code == 2 ? 1u << (2 * i) : 0);
            }
        }
    }
    if (!active)
    {
        return direct;
    }
    // Where a mirror light shone until it moved away, no ray meets anything that changed.
    for (uint i = 0; i < frame.formerMirrorLightCount; ++i)
    {
        MirrorLight m = frame.mirrorLights[frame.mirrorLightCount + i];
        const float kSpread = 0.01; // Radians; twice the radius of the sun.
        float distance;
        float total;
        if (reachesMirrorLight(frame, m, r.position, -m.direction, kSpread, distance, total))
        {
            markSignal(gParams.signals.emission, pixel, kSignalDynamicDirect);
        }
    }
    return max(direct, float3(0.0));
}

// The sky: one shadow ray towards the winner of kDiSkyCandidates. Its light joins the indirect signals,
// whose filters are made for light from the whole hemisphere. Its shadow ray sets no dynamic mark: under
// an open sky some ray meets a mover nearly everywhere, and what the mover hides there is little.
void shadeSky(FrameConstants* frame, uint2 pixel, DiReceiver r, inout Random random)
{
    if (frame.skyProbability <= 0.0)
    {
        return;
    }
    DiStream stream = DiStream();
    for (uint i = 0; i < kDiSkyCandidates; ++i)
    {
        DiSample s = noSample();
        s.light = kDiLightSky;
        SkySample sky = sampleSky(frame, random.next2());
        s.point = sky.direction;
        float pdf = sky.pdf;
        float target = targetPdf(frame, s, r);
        stream.add(s, pdf > 0.0 ? target / (float(kDiSkyCandidates) * pdf) : 0.0, target, 0.0, random.next());
    }
    DiReservoir winner = stream.finish();
    if (winner.weight <= 0.0)
    {
        return;
    }
    DiEval e = evaluateSample(frame, winner.sample, r);
    float3 weight = winner.weight * shadowTransmittance(frame, receiverOrigin(r, e.direction), e.direction, e.distance);
    addDiffuse(gParams.signals, pixel, e.diffuse * weight, e.distance, frame.exposure);
    addSpecular(gParams.signals, pixel, e.specular * weight, e.distance, frame.exposure);
}

// The DI loop samples its first rays in light order, using exactly two random draws per light.
void markUncovered(FrameConstants* frame, uint2 pixel, DiReceiver r, uint reachedMask, Random start)
{
    if (gParams.previousBlockers == nullptr || reachedMask == 0 || frame.directionalCount == 0)
    {
        return;
    }
    float2 p = previousPixel(frame, pixel, gStorageTextures[gParams.motion][pixel].xy);
    if (!all(p >= 0.0) || !all(p < float2(frame.prevInternalExtent)))
    {
        return;
    }
    uint2 q = uint2(p);
    uint index = q.y * frame.prevInternalExtent.x + q.x;
    uint key = gParams.previousBlockers[index];
    uint i = key >> 24;
    if (i >= min(frame.directionalCount, kShadowLights))
    {
        return;
    }
    LightRecord light = frame.lights[i];
    uint blocker = key & 0xFFFFFFu;
    if ((reachedMask & (1u << i)) == 0 || light.changed != 0 || !movingInstance(frame, blocker))
    {
        return;
    }
    Random random = start;
    for (uint j = 0; j < i; ++j)
    {
        random.next2();
    }
    float2 u = random.next2();
    u.x = diskImportance(u.x);
    LightSample ls = sampleLight(light, r.position, u);
    float3 origin = receiverOrigin(r, ls.direction);
    float4 ray = rayToEnd(origin, r.position, ls.direction, ls.distance);
    if (abs(dot(ls.direction, r.geometric)) >= 0.05 && wasBlocked(frame, gParams.previousHits[index], blocker, origin, ray))
    {
        markSignal(gParams.signals.emission, pixel, kSignalUncovered);
    }
}

[shader("compute")]
[numthreads(8, 8, 1)]
void diReuseMain(uint3 id : SV_DispatchThreadID, uint local : SV_GroupIndex)
{
    // No early return: shadeDirectional has barriers.
    FrameConstants* frame = gParams.frame;
    bool inside = all(id.xy < frame.extent);
    uint index = id.y * frame.extent.x + id.x;
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, min(id.xy, frame.extent - 1)));
    bool active = inside && r.valid && (frame.flags & kFrameDirectLighting) != 0;
    Random random = Random(id.xy, frame.frameIndex, kRandomDiReuse);
    DiReservoir reservoir = emptyReservoir();
    DiEval e = {};
    float3 transmittance = float3(0.0);
    uint blocker = kInvalidInstance;
    if (active)
    {
        reservoir = gParams.reservoirs[index];
        if (gParams.spatial != 0)
        {
            reservoir = spatialReuse(frame, id.xy, reservoir, r, random);
        }
        e = evaluateSample(frame, reservoir.sample, r);
        if (reservoir.weight > 0.0 && any(e.value > 0.0))
        {
            transmittance = receiverTransmittance(frame, r, e.direction, e.distance, blocker);
            // A moving emitter drags the edges of its shadows along. Where it is in sight its light changes
            // smoothly, and noisily: two frames of history (dn_temporal) would show the grain.
            bool follows = dynamicEmitter(frame, reservoir.sample);
            bool edge = movingInstance(frame, blocker) || (follows && all(transmittance <= 0.0));
            if (edge || follows)
            {
                markSignal(gParams.signals.emission, id.xy, edge ? kSignalDynamicDirect : kSignalMovingEmitter);
            }
        }
    }
    Random directionalRandom = random;
    uint shadows;
    uint reachedMask;
    uint2 evidence;
    float3 direct = shadeDirectional(frame, id.xy, local == 0, active, r, random, evidence, reachedMask, shadows);
    if (active)
    {
        markUncovered(frame, id.xy, r, reachedMask, directionalRandom);
        shadeSky(frame, id.xy, r, random);
        if (any(transmittance > 0.0))
        {
            float weight = min(reservoir.weight, e.maxWeight);
            direct += shadeDirect(frame, id.xy, r, e, transmittance * weight);
        }
        else
        {
            // Occluded here: keep the confidence but not the sample, as for an occluded initial winner.
            reservoir.sample = noSample();
            reservoir.sample.normal = blocker; // For di_candidates of the next frame.
            reservoir.weight = 0.0;
        }
        if (any(direct > 0.0) || shadows != 0)
        {
            addDirect(gParams.signals, id.xy, direct, shadows, frame.exposure);
        }
    }
    if (inside)
    {
        DiHistory history;
        history.surface = packSurface(r);
        history.reservoir = reservoir;
        gParams.history[index] = history;
        gParams.blockers[index] = evidence.x;
        if (evidence.x != kInvalidInstance)
        {
            InstanceRecord caster = frame.instances[evidence.x & 0xFFFFFFu];
            DiShadowHit hit;
            hit.primitive = (caster.blasLod << 30) | evidence.y;
            hit.mesh = caster.mesh;
            gParams.hits[index] = hit;
        }
    }
}
