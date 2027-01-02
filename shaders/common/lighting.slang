// SPDX-License-Identifier: Apache-2.0
// The direct lighting of secondary path vertices (Charter §9.4, §10): one §4.1 selection sample
// and one shadow ray (common/trace.slang) per vertex. Primary surfaces use direct_light.slang instead
// (docs/rendering.md §4.2).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/light_mix.slang";
import "common/lights.slang";
import "common/mirror_lights.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/trace.slang";

// Shadow rays of contributions darker than this, in exposed luminance, are traced with a probability
// in proportion to it (docs/rendering.md §5.1): most of them light a distant or grazing surface that no
// pixel would show.
static const float kNeeRouletteExposed = 0.05;

// The most solid angle that one sample of an emissive triangle stands for, without the choice between the sun, the
// sky and the rest: four times the whole sphere. The points of a triangle are drawn by area, so beside one the
// sample has no bound: rays that ended next to a glowing frame brought back a hundred times its light, which lit
// the pixels of thin faces for a frame. The margin leaves alone the triangles that are seldom drawn.
static const float kMaxSampleSolidAngle = 16.0 * kPi;

// `directional` of sampleDirect: draw an emitter from the mix instead.
static const uint kDrawEmitter = 0xFFFFFFFFu;

// Finite emitters drawn at a vertex, of which one gets the shadow ray. With a single draw by power, one vertex in many
// caught the lamp beside it, and brought its light for all the lamps it might have drawn: the few rays of a ceiling
// above a bar lit it in blots, and the metal below it showed bright dots.
static const uint kVertexLightDraws = 8;
// The least cosine the choice between the draws counts a light with, so that none a transmitter shows is left out.
static const float kDrawMinCosine = 0.05;

// One of kVertexLightDraws samples of finite emitters at `p`, in proportion to its light on a surface of normal `n`.
// The sample stands for all the draws (resampled importance sampling); its pdf remains that of one.
LightSample drawFiniteEmitter(FrameConstants* frame, EmitterMix mix, float3 p, float3 n, inout Random random,
                              inout uint kind)
{
    LightSample kept = noLightSample();
    float keptWeight = 0.0;
    float sum = 0.0;
    [loop]
    for (uint i = 0; i < kVertexLightDraws; ++i)
    {
        uint drawn;
        float pick = mix.directional + mix.sky + mix.finite * random.next();
        LightSample ls = sampleEmitters(frame, mix, p, float3(pick, random.next2()), drawn);
        float weight = ls.valid ? luminance(ls.value) * max(dot(n, ls.direction), kDrawMinCosine) : 0.0;
        sum += weight;
        if (random.next() * sum < weight)
        {
            kept = ls;
            kind = drawn;
            keptWeight = weight;
        }
    }
    if (keptWeight > 0.0)
    {
        kept.value *= sum / (float(kVertexLightDraws) * keptWeight);
    }
    return kept;
}

// One NEE sample (§4.1) of the light `lobes` reflect towards `v` at a secondary path vertex `p`:
// one selection sample over every emitter, the full BSDF and one shadow ray. The sample has weight
// 1, except on the sky and emissive triangles with `specularShare` > 0: a continuation ray that
// samples the specular lobes with that probability collects those too, so their specular part takes
// the power heuristic. `geometric` is the geometric normal on the viewer's side; with `vertexScale`
// it offsets the shadow ray (offsetRayOrigin). Light from behind it reaches only a diffuse
// transmitter (§3.1).
// `lightAlpha` > 0: the vertex lights a rough surface, and reflects the lights with at least this GGX alpha.
// The sample is drawn from `mix` and teaches its `cell` (common/light_mix.slang; kNoMixCell: none).
// `mirrorSide`: the light a flat mirror reflects of the directional lights is left to the NEE of the
// vertex before (common/mirror_lights.slang).
float3 sampleDirect(FrameConstants* frame, EmitterMix mix, uint cell, float3 p, float vertexScale, float3 geometric,
                    float3 n, float3 v, BsdfLobes lobes, inout Random random, bool interfaceOnly = false,
                    float specularShare = 0.0, bool mirrorSide = false, uint directional = kDrawEmitter,
                    float lightAlpha = 0.0)
{
    uint kind = kEmitterLight;
    float pick = directional == kDrawEmitter ? random.next() : 0.0;
    LightSample ls;
    uint group = pick < mix.directional + mix.sky ? 0 : 1;
    if (directional == kDrawEmitter && group == 1 && !interfaceOnly)
    {
        ls = drawFiniteEmitter(frame, mix, p, n, random, kind);
    }
    else if (directional == kDrawEmitter)
    {
        ls = sampleEmitters(frame, mix, p, float3(pick, random.next2()), kind);
    }
    else if (directional < frame.directionalCount)
    {
        ls = sampleLight(frame.lights[directional], p, random.next2());
    }
    else
    {
        ls = sampleMirrorLight(frame, directional - frame.directionalCount, p, random.next2());
    }
    float share = group == 0 ? mix.sky : mix.finite;
    bool behind = dot(ls.direction, geometric) <= 0.0;
    if (!ls.valid || (behind && !transmitsDiffuse(lobes)) || (mirrorSide && ls.directional))
    {
        learnMix(frame, cell, group, 0.0, 0.0);
        return float3(0.0);
    }
    bool shared = (kind == kEmitterTriangle || kind == kEmitterSky) && specularShare > 0.0 && !behind;
    BsdfLobes lit = lobes;
    if (!shared)
    {
        lit.alpha = max(lit.alpha, lightAlpha);
        lit.alphaT = max(lit.alphaT, lightAlpha);
        lit.alphaB = max(lit.alphaB, lightAlpha);
        lit.coatAlpha = max(lit.coatAlpha, lightAlpha);
    }
    BsdfValue f = evaluateLobes(lit, n, v, ls.direction);
    float specularWeight = 1.0;
    if (shared)
    {
        // The continuation's specular ray samples the same emitters (vertexIndirect): MIS.
        BsdfLobes b = widenedSpecular(lobes);
        float pdf = specularShare * specularLobePdf(b, specularLobePicks(b, dot(n, v)), n, v, ls.direction);
        specularWeight = pdf > 0.0 ? powerHeuristic(ls.pdf, pdf) : 1.0;
    }
    float bound = kind == kEmitterTriangle ? min(1.0, kMaxSampleSolidAngle * ls.pdf / share) : 1.0;
    float3 contribution = (f.diffuse + f.specular * specularWeight) * ls.value * bound;
    float3 origin = offsetRayOrigin(p, behind ? -geometric : geometric, vertexScale);
    float4 ray = rayToEnd(origin, p, ls.direction, ls.distance);
    float unshadowed = luminance(contribution);
    if (!(unshadowed > 0.0))
    {
        learnMix(frame, cell, group, 0.0, 0.0);
        return float3(0.0);
    }
    float traced = unshadowed * frame.exposure / kNeeRouletteExposed;
    if (traced < 1.0)
    {
        if (random.next() >= traced)
        {
            learnMix(frame, cell, group, unshadowed * share, unshadowed * share);
            return float3(0.0);
        }
        contribution /= traced;
    }
    // Interface NEE stops at further glass (§9.5); only opaque vertices see through it.
    if (interfaceOnly)
    {
        return segmentClear(frame, origin, ray.xyz, ray.w, kTlasMaskOpaque | kTlasMaskTransmissive, ls.mirrorLight)
                   ? contribution : float3(0.0);
    }
    float3 transmittance = shadowTransmittance(frame, origin, ray.xyz, ray.w, ls.mirrorLight);
    learnMix(frame, cell, group, unshadowed * share * luminance(transmittance), unshadowed * share);
    return contribution * transmittance;
}
