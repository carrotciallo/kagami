// SPDX-License-Identifier: Apache-2.0
// The light of a surface that shows as an image, in or behind glass (docs/rendering.md §9.2): its direct light by
// resampling many candidates, as in plain view, and the indirect light of a path vertex.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/glass_paths.slang";
import "common/light_candidates.slang";
import "common/light_samples.slang";
import "common/lighting.slang";
import "common/lights.slang";
import "common/mirror_lights.slang";
import "common/path.slang";
import "common/random.slang";
import "common/trace.slang";

// Direct light `x` reflects towards `x.v`: RIS estimates of the directional lights and of the rest, each with a shadow
// ray (rayChance). With the light tiles
// of di_presample (`tiles`, else null) its finite emitters are chosen from as many candidates as at a surface in
// plain view: of four drawn anew each, few reach a point among hundreds of lamps, and glass showed black with
// bright dots.
float3 risDirect(FrameConstants* frame, DiTileSample* tiles, PathVertex x, bool highlight, inout Random random)
{
    EmitterMix mix = frameMix(frame);
    mix.sky = highlight ? 0.0 : mix.sky; // The reflection ray has it.
    uint lightCandidates = highlight ? kHighlightCandidates : kDiLightCandidates;
    // The tiles' candidates leave mirror lobes out (directLobes).
    bool tiled = tiles != nullptr && frame.finiteProbability > 0.0 && baseRoughness(x.lobes) >= kMirrorRoughness;
    if (tiled)
    {
        float others = mix.directional + mix.sky;
        mix.directional = others > 0.0 ? mix.directional / others : 0.0;
        mix.sky = others > 0.0 ? 1.0 - mix.directional : 0.0;
        mix.finite = 0.0;
    }
    float3 n = x.material.normal;
    RisLight ris[2] = { RisLight(), RisLight() };
    for (uint i = 0; i < kRisCandidates && mix.directional + mix.sky + mix.finite > 0.0; ++i)
    {
        uint kind;
        LightSample ls = sampleEmitters(frame, mix, x.position, float3(random.next(), random.next2()), kind);
        if (ls.valid && (dot(ls.direction, x.geometric) > 0.0 || transmitsDiffuse(x.lobes)))
        {
            BsdfValue f = evaluateLobes(x.lobes, n, x.v, ls.direction);
            ris[ls.directional ? 0 : 1].add(ls, (f.diffuse + f.specular) * ls.value, random);
        }
    }
    if (tiled)
    {
        DiReceiver r = {};
        r.valid = true;
        r.position = x.position;
        r.geometric = x.geometric;
        r.v = x.v;
        r.material = x.material;
        r.lobes = x.lobes;
        DiStream stream = DiStream();
        uint tile = min(uint(random.next() * float(kDiTileCount)), kDiTileCount - 1);
        for (uint i = 0; i < lightCandidates; ++i)
        {
            addLightCandidate<kDiCandidateDraws>(frame, tiles, r, tile, float(lightCandidates * kDiCandidateDraws), 0.0,
                                                 stream, random);
        }
        if (stream.weightSum > 0.0)
        {
            DiReservoir winner = stream.finish();
            DiEval e = evaluateSample(frame, winner.sample, r);
            LightSample ls = noLightSample();
            ls.direction = e.direction;
            ls.distance = e.distance;
            ris[1].add(ls, e.value * (boundedWeight(frame, winner, e) * float(kRisCandidates)), random);
        }
    }
    uint first = ris[0].weightSum >= ris[1].weightSum ? 0 : 1;
    float3 light = float3(0.0);
    for (uint i = 0; i < 2; ++i)
    {
        RisLight group = ris[i ^ first];
        float3 unshadowed = group.unshadowed();
        float chance = rayChance(frame, luminance(unshadowed), luminance(light));
        if (!(group.weightSum > 0.0) || random.next() >= chance)
        {
            continue;
        }
        bool behind = dot(group.direction, x.geometric) <= 0.0;
        float3 origin = offsetRayOrigin(x.position, behind ? -x.geometric : x.geometric, x.vertexScale);
        float4 ray = rayToEnd(origin, x.position, group.direction, group.distance);
        light += unshadowed / chance * shadowTransmittance(frame, origin, ray.xyz, ray.w, group.mirrorLight);
    }
    return light;
}

// Light vertex `v` reflects towards `v.v`: `base` (its emission where no ray collects it), RIS
// direct light and, with `indirect`, the radiance cache plus its reflection ray (vertexIndirect).
float3 shadeVertex(FrameConstants* frame, DiTileSample* tiles, PathVertex v, float3 base, bool indirect,
                   bool highlight, inout Random random)
{
    float3 radiance = base;
    if (directLightingOn(frame))
    {
        radiance += risDirect(frame, tiles, v, highlight, random);
    }
    if (indirect)
    {
        radiance += vertexIndirect(frame, v, 0.0, 0.0, random);
    }
    return radiance;
}
