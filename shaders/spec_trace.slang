// SPDX-License-Identifier: Apache-2.0
// Glossy and mirror indirect specular (docs/rendering.md §5.3) on pixels below the roughness cutoff:
// one VNDF-sampled reflection ray, whose hit sends back one NEE sample plus vertexIndirect. The
// first hit adds no emission and a miss no sky, which ReSTIR DI owns, except on mirror pixels
// (§4.3): DI shades only their diffuse lobe, so the exact reflection collects emitters, sun disks
// and sky itself, with no MIS. Rougher pixels take their specular lobe from the GI sample instead.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";
import "common/atmosphere.slang";
import "common/bsdf.slang";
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
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(gParams.gbuffer, id.xy));
    if (!r.valid || roughSpecular(r))
    {
        return;
    }
    Random random = Random(id.xy, frame.frameIndex, 8);
    float3 n = r.material.normal;
    float nv = dot(n, r.v);
    if (nv <= kBsdfMinCos)
    {
        return;
    }
    bool mirror = r.material.roughness < kMirrorRoughness;
    float3 direction;
    float3 weight;
    if (mirror)
    {
        direction = reflect(-r.v, n);
        weight = specularAlbedo(frame.bsdfLuts, r.material, nv);
    }
    else
    {
        float3 t;
        float3 b;
        basis(n, t, b);
        float3 hLocal = sampleVndf(float3(dot(r.v, t), dot(r.v, b), nv), r.lobes.alpha, random.next2());
        float3 h = t * hLocal.x + b * hLocal.y + n * hLocal.z;
        direction = reflect(-r.v, h);
        float a2 = r.lobes.alpha * r.lobes.alpha;
        float pdf = smithG1(nv, a2) * ggxD(saturate(dot(n, h)), a2) / (4.0 * nv);
        weight = pdf > 0.0 ? evaluateLobes(r.lobes, n, r.v, direction).specular / pdf : float3(0.0);
    }
    if (dot(direction, r.geometric) <= 0.0 || dot(direction, n) <= kBsdfMinCos || all(weight <= 0.0))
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
