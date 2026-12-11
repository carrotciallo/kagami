// SPDX-License-Identifier: Apache-2.0
// Glossy and mirror indirect specular (docs/rendering.md §5.3) on pixels with a lobe below the
// roughness cutoff, base or clearcoat (§3.1): one VNDF-sampled reflection ray of one of them, whose
// hit sends back one NEE sample plus vertexIndirect. The first hit adds no emission and a miss no
// sky, which ReSTIR DI owns, except on mirror lobes (§4.3): DI leaves them out, so the exact
// reflection collects emitters, sun disks and sky itself, with no MIS. Rougher lobes take their
// light from the GI sample instead.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";
import "common/atmosphere.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/gbuffer.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/path.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/restir_gi.slang";
import "common/sampling.slang";

[[vk::push_constant]] ConstantBuffer<SpecTraceParams> gParams;

static const float kSpecTextureLod = 0.0;

// Light along a mirror reflection that DI leaves to this pass: area lights in front of the hit,
// the emission of the surface hit, or on a miss the environment with its sun disks.
float3 mirrorEmission(FrameConstants* frame, float3 origin, float3 direction, bool found, PathVertex x)
{
    if (!directLightingOn(frame))
    {
        return found ? float3(0.0) : environmentRadiance(frame, direction); // vertexDirect has the emission.
    }
    float3 radiance = float3(0.0);
    for (uint i = 0; i < frame.lightCount; ++i)
    {
        LightHit hit;
        if (intersectLight(frame.lights[i], origin, direction, hit) &&
            (!found || hit.distance <= x.distance * 1.001 + 1e-4))
        {
            radiance += hit.radiance;
        }
    }
    if (!found)
    {
        return radiance + environmentRadiance(frame, direction);
    }
    // Light proxies are the visible surfaces of the analytic lights intersected above.
    return x.cacheable && !x.lightProxy ? radiance + x.material.emission : radiance;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void specTraceMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent) || (frame.flags & kFrameIndirectLighting) == 0)
    {
        return;
    }
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, id.xy));
    if (!r.valid || roughSpecular(r))
    {
        return;
    }
    Random random = Random(id.xy, frame.frameIndex, 8);
    // One ray for the smooth lobes, base or clearcoat, picked by their albedos (§3.1).
    BsdfLobes lobes = r.lobes;
    float3 n = r.material.normal;
    float nv = dot(n, r.v);
    bool baseSmooth = baseRoughness(lobes) < kSpecTraceMaxRoughness && nv > kBsdfMinCos;
    bool coatSmooth = lobes.coat > 0.0 && lobes.coatRoughness < kSpecTraceMaxRoughness &&
                      dot(lobes.coatNormal, r.v) > kBsdfMinCos;
    float baseWeight = baseSmooth ? luminance(baseSpecularAlbedo(lobes, nv)) : 0.0;
    float coatWeight = coatSmooth ? coatAlbedo(lobes) : 0.0;
    if (!(baseWeight + coatWeight > 0.0))
    {
        return;
    }
    float coatChance = coatWeight / (baseWeight + coatWeight);
    // Draws only when both lobes are smooth, so uncoated materials keep their random sequence.
    bool coat = coatChance >= 1.0 || (coatChance > 0.0 && random.next() < coatChance);
    float chance = coat ? coatChance : 1.0 - coatChance;
    float3 lobeNormal = coat ? lobes.coatNormal : n;
    bool mirror = (coat ? lobes.coatRoughness : baseRoughness(lobes)) < kMirrorRoughness;
    lobes.baseSpecularOn = coat ? 0.0 : 1.0;
    lobes.coatOn = coat ? 1.0 : 0.0;
    lobes.sheenOn = 0.0;
    float3 direction;
    float3 weight;
    if (mirror)
    {
        direction = reflect(-r.v, lobeNormal);
        weight = (coat ? float3(coatAlbedo(lobes)) : baseSpecularAlbedo(lobes, nv)) / chance;
    }
    else
    {
        direction = coat ? sampleCoatDirection(lobes, r.v, random.next2())
                         : reflect(-r.v, sampleBaseNormal(lobes, n, r.v, random.next2()));
        float pdf = coat ? coatReflectionPdf(lobes, r.v, direction) : baseReflectionPdf(lobes, n, r.v, direction);
        weight = pdf > 0.0 ? evaluateLobes(lobes, n, r.v, direction).specular / (pdf * chance) : float3(0.0);
    }
    if (dot(direction, r.geometric) <= 0.0 || dot(direction, lobeNormal) <= kBsdfMinCos || all(weight <= 0.0))
    {
        return;
    }
    float3 origin = offsetRayOrigin(r.position, r.geometric);
    PathVertex x;
    bool found = traceVertex(frame, origin, direction, kSpecTextureLod, x);
    float3 radiance = mirror ? mirrorEmission(frame, origin, direction, found, x) : float3(0.0);
    if (found)
    {
        radiance += vertexDirect(frame, x, random) + vertexIndirect(frame, x, kSpecTextureLod, true, random);
    }
    else if (!mirror)
    {
        radiance += missRadiance(frame, direction);
    }
    float3 value = weight * radiance;
    if (!all(isfinite(value)))
    {
        return;
    }
    addSpecular(gParams.signals, id.xy, value, found ? length(x.position - r.position) : kMaxHitDistance,
                frame.exposure);
}
