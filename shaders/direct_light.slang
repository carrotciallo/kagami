// SPDX-License-Identifier: Apache-2.0
// Direct light (docs/rendering.md §4.2): each pixel resamples (Talbot 2005) the finite emitters, the
// directional lights and the sky, and traces a shadow ray to the strongest of the three, and to the others as
// far as its light leaves them to be seen. Nothing is reused from other pixels or frames, as the network takes
// noise that pixels share for light. Lighting fewer pixels is no good here: a quarter of them doubled
// the error.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/environment.slang";
import "common/gbuffer.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/mirror_lights.slang";
import "common/random.slang";
import "common/light_samples.slang";
import "common/light_candidates.slang";
import "common/light_way.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<DirectLightParams> gParams;

static const uint kLightGroups = 3; // Directional lights, finite emitters, the sky.

struct Winner
{
    DiEval light;
    float weight; // One over the density of the sample; 0 for none.
    uint mirrorLight;
};

// Rays towards the reflections of lamps, which light samples hardly find in a smooth surface.
uint reflectedCandidates(DiReceiver r)
{
    bool metal = r.material.metallic > 0.5;
    return r.material.roughness < kDiBsdfCandidateMaxRoughness                ? 1
           : metal && r.material.roughness < kDiBsdfCandidateMaxMetalRoughness ? kDiMetalBsdfCandidates
                                                                               : 0;
}

Winner finiteWinner<let kSmooth : bool>(FrameConstants* frame, DiReceiver r, uint baseTile, inout Random random)
{
    Winner w = {};
    w.mirrorLight = kNoMirrorLight;
    if (frame.finiteProbability <= 0.0)
    {
        return w;
    }
    bool metal = r.material.metallic > 0.5;
    uint candidates = metal ? kDiMetalLightCandidates : kDiLightCandidates;
    uint bsdfCandidates = kSmooth ? reflectedCandidates(r) : 0;
    float lightCount = float(candidates * kDiDirectDraws);
    DiStream stream = DiStream();
    for (uint i = 0; i < bsdfCandidates; ++i)
    {
        float pdf;
        DiSample s = traceBsdfCandidate(frame, r, float3(random.next(), random.next2()), pdf);
        if (pdf > 0.0)
        {
            float target = targetPdf(frame, s, r);
            float mixture = lightCount * lightSamplePdf(frame, s, r.position) + float(bsdfCandidates) * pdf;
            stream.add(s, target / mixture, target, random.next());
        }
    }
    for (uint i = 0; i < candidates; ++i)
    {
        // Share 2 L1-hot tile pools (2048 i.i.d. entries) per 8x8 workgroup, while each pixel independently
        // picks its own random groups so OIDN sees zero correlated block noise.
        uint tile = (baseTile + (i & 1u)) % kDiTileCount;
        addLightCandidate<kDiDirectDraws>(frame, gParams.tiles, r, tile, lightCount, float(bsdfCandidates), stream,
                                          random);
    }
    DiReservoir reservoir = stream.finish();
    if (reservoir.weight > 0.0)
    {
        w.light = evaluateSample(frame, reservoir.sample, r);
        w.weight = boundedWeight(frame, reservoir, w.light);
    }
    return w;
}

Winner directionalWinner(FrameConstants* frame, DiReceiver r, inout Random random)
{
    Winner w = {};
    w.mirrorLight = kNoMirrorLight;
    float sum = 0.0;
    float chosen = 0.0;
    uint count = frame.directionalCount + frame.mirrorLightCount;
    for (uint i = 0; i < count; ++i)
    {
        bool mirrored = i >= frame.directionalCount;
        uint mirrorLight = mirrored ? i - frame.directionalCount : kNoMirrorLight;
        LightRecord light = mirrored ? mirroredLight(frame, frame.mirrorLights[mirrorLight]) : frame.lights[i];
        float2 u = random.next2();
        LightSample ls = sampleLight(light, r.position, float2(diskImportance(u.x), u.y));
        if ((r.toon && i == frame.toonKey) || (dot(ls.direction, r.geometric) <= 0.0 && !transmitsDiffuse(r.lobes)))
        {
            continue;
        }
        BsdfValue f = evaluateLobes(directLobes(r), r.material.normal, r.v, ls.direction);
        DiEval e = {};
        e.direction = ls.direction;
        e.distance = ls.distance;
        e.diffuse = f.diffuse * light.color * light.intensity;
        e.specular = f.specular * light.color * light.intensity;
        e.value = e.diffuse + e.specular;
        float total;
        if (mirrored && !reachesMirrorLight(frame, frame.mirrorLights[mirrorLight], r.position, ls.direction, 0.0,
                                            e.distance, total))
        {
            continue;
        }
        e.distance *= mirrored ? 0.999 : 1.0;
        float target = luminance(e.value);
        if (streamWeight(sum, target, random.next()))
        {
            w.light = e;
            w.mirrorLight = mirrorLight;
            chosen = target;
        }
    }
    w.weight = chosen > 0.0 ? sum / chosen : 0.0;
    return w;
}

Winner skyWinner(FrameConstants* frame, DiReceiver r, inout Random random)
{
    Winner w = {};
    w.mirrorLight = kNoMirrorLight;
    if (frame.skyProbability <= 0.0)
    {
        return w;
    }
    DiStream stream = DiStream();
    for (uint i = 0; i < kDiSkyCandidates; ++i)
    {
        SkySample sky = sampleSky(frame, random.next2());
        DiSample s = noSample();
        s.light = kDiLightSky;
        s.point = sky.direction;
        float target = targetPdf(frame, s, r);
        stream.add(s, sky.pdf > 0.0 ? target / (float(kDiSkyCandidates) * sky.pdf) : 0.0, target, random.next());
    }
    DiReservoir reservoir = stream.finish();
    w.weight = reservoir.weight;
    w.light = evaluateSample(frame, reservoir.sample, r);
    return w;
}

float broughtBy(Winner w)
{
    return luminance(w.light.value) * w.weight;
}

void directLight<let kSmooth : bool>(uint2 pixel, uint2 groupId)
{
    FrameConstants* frame = gParams.frame;
    if (any(pixel >= frame.extent) || (frame.flags & kFrameDirectLighting) == 0)
    {
        return;
    }
    bool extended;
    GBufferPixel g = loadCoreGBuffer(frame, gParams.gbuffer, pixel, extended);
    if (kExtendedMaterials && kSmooth && extended)
    {
        extendMaterial(frame, gParams.gbuffer, pixel, g);
    }
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, g);
    if (!r.valid || (extended || reflectedCandidates(r) > 0) != kSmooth)
    {
        return;
    }
    Random random = Random(pixel, frame.frameIndex, kRandomDirectLight);
    uint baseTile = pcgHash(groupId.x + groupId.y * 4096u + frame.frameIndex * 2654435761u) % kDiTileCount;
    Winner winners[kLightGroups] = {directionalWinner(frame, r, random),
                                    finiteWinner<kSmooth>(frame, r, baseTile, random), skyWinner(frame, r, random)};
    float3 left = float3(broughtBy(winners[0]), broughtBy(winners[1]), broughtBy(winners[2]));
    float arrived = 0.0;
    float3 direct = float3(0.0);
    float most = 0.0;
    float3 way = float3(0.0);
    for (uint i = 0; i < kLightGroups; ++i)
    {
        float next = max(left.x, max(left.y, left.z));
        if (!(next > 0.0))
        {
            break;
        }
        uint k = left.x == next ? 0 : left.y == next ? 1 : 2;
        left[k] = 0.0;
        float chance = rayChance(frame, next, arrived);
        if (random.next() >= chance)
        {
            continue;
        }
        Winner w = winners[k];
        uint blocker;
        float blockerDistance;
        float3 arrives = (w.weight / chance) * receiverTransmittance(frame, r, w.light.direction, w.light.distance,
                                                                     w.mirrorLight, blocker, blockerDistance);
        float brought = luminance(w.light.value * arrives);
        arrived += brought;
        if (brought > most)
        {
            most = brought;
            way = w.light.direction;
        }
        direct += w.light.specular * arrives;
        if (!subsurfaceElsewhere(frame, r))
        {
            direct += w.light.diffuse * arrives;
        }
    }
    if (any(direct > 0.0))
    {
        addDirect(gParams.signals, pixel, direct, frame.exposure, most > 0.0 ? packWay(reflect(way, r.mirror)) : 0.0);
    }
}

// Two kernels: a second ray query and the lobes of extended materials cost every
// thread registers, together 1.3 ms at 1080p (RX 7900 XT), but only smooth and extended surfaces need them.
[shader("compute")]
[numthreads(8, 8, 1)]
void directLightMain(uint3 id : SV_DispatchThreadID, uint3 groupId : SV_GroupID)
{
    directLight<false>(id.xy, groupId.xy);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void directLightSmoothMain(uint3 id : SV_DispatchThreadID, uint3 groupId : SV_GroupID)
{
    directLight<true>(id.xy, groupId.xy);
}
