// SPDX-License-Identifier: Apache-2.0
// Direct light where a network denoises (docs/rendering.md §7.11), in place of ReSTIR DI: each pixel resamples (Talbot
// 2005) the finite emitters, the directional lights and the sky, and traces one shadow ray to the winner of all.
// Nothing is reused from other pixels or frames, as the network takes noise that pixels share for light, and nothing
// is kept for the engine's own denoiser. Fewer pixels with more light each are no good here: a quarter of them
// doubled the error.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/environment.slang";
import "common/gbuffer.slang";
import "common/lights.slang";
import "common/mirror_lights.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/restir_di_candidates.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<NetworkDirectParams> gParams;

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

Winner finiteWinner<let kSmooth : bool>(FrameConstants* frame, DiReceiver r, inout Random random)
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
    float lightCount = float(candidates * kDiCandidateDraws);
    DiStream stream = DiStream();
    for (uint i = 0; i < bsdfCandidates; ++i)
    {
        float pdf;
        DiSample s = traceBsdfCandidate(frame, r, float3(random.next(), random.next2()), pdf);
        if (pdf > 0.0)
        {
            float target = targetPdf(frame, s, r);
            float mixture = lightCount * lightSamplePdf(frame, s, r.position) + float(bsdfCandidates) * pdf;
            stream.add(s, target / mixture, target, 0.0, random.next());
        }
    }
    for (uint i = 0; i < candidates; ++i)
    {
        uint tile = min(uint(random.next() * float(kDiTileCount)), kDiTileCount - 1);
        addLightCandidate(frame, gParams.tiles, r, tile, lightCount, float(bsdfCandidates), stream, random);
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
        stream.add(s, sky.pdf > 0.0 ? target / (float(kDiSkyCandidates) * sky.pdf) : 0.0, target, 0.0, random.next());
    }
    DiReservoir reservoir = stream.finish();
    w.weight = reservoir.weight;
    w.light = evaluateSample(frame, reservoir.sample, r);
    return w;
}

void networkDirect<let kSmooth : bool>(uint2 pixel)
{
    FrameConstants* frame = gParams.frame;
    if (any(pixel >= frame.extent) || (frame.flags & kFrameDirectLighting) == 0)
    {
        return;
    }
    bool extended;
    GBufferPixel g = loadCoreGBuffer(frame, gParams.gbuffer, pixel, extended);
    if (kSmooth && extended)
    {
        extendMaterial(frame, gParams.gbuffer, pixel, g);
    }
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, g);
    if (!r.valid || (extended || reflectedCandidates(r) > 0) != kSmooth)
    {
        return;
    }
    Random random = Random(pixel, frame.frameIndex, kRandomDiCandidates);
    Winner chosen = finiteWinner<kSmooth>(frame, r, random);
    float sum = luminance(chosen.light.value) * chosen.weight;
    for (uint i = 0; i < 2; ++i)
    {
        Winner w = i == 0 ? directionalWinner(frame, r, random) : skyWinner(frame, r, random);
        if (streamWeight(sum, luminance(w.light.value) * w.weight, random.next()))
        {
            chosen = w;
        }
    }
    float brought = luminance(chosen.light.value);
    if (!(sum > 0.0 && brought > 0.0))
    {
        return;
    }
    uint blocker;
    float blockerDistance;
    float3 arrives = (sum / brought) *
                     receiverTransmittance(frame, r, chosen.light.direction, chosen.light.distance, chosen.mirrorLight,
                                           blocker, blockerDistance);
    float3 direct = chosen.light.specular * arrives;
    float3 diffuse = chosen.light.diffuse * arrives;
    if (all(r.material.subsurfaceRadius <= 0.0)) // Else the subsurface pass brings the diffuse light.
    {
        direct += diffuse;
    }
    if (any(direct > 0.0))
    {
        addDirect(gParams.signals, pixel, direct, 0, frame.exposure);
    }
}

// Two kernels, as with gi_trace and its glass: a second ray query and the lobes of extended materials cost every
// thread registers, together 1.3 ms at 1080p (RX 7900 XT), but only smooth and extended surfaces need them.
[shader("compute")]
[numthreads(8, 8, 1)]
void networkDirectMain(uint3 id : SV_DispatchThreadID)
{
    networkDirect<false>(id.xy);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void networkDirectSmoothMain(uint3 id : SV_DispatchThreadID)
{
    networkDirect<true>(id.xy);
}
