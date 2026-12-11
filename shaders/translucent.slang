// SPDX-License-Identifier: Apache-2.0
// Forward translucency (docs/rendering.md §9.1, §9.2). Blended and transmissive instances skip the
// VisBuffer in the real-time modes; after the opaque radiance is resolved they are drawn back to
// front with the VisBuffer task and mesh stages and this fragment stage, which shades each surface
// in full: RIS direct light, the radiance cache and one reflection ray for the reflected light, and
// for transmissive materials one refracted path through up to kMaxRefractionInterfaces
// interfaces, which collects emitters by hitting them (weight 1, as in the reference). Output is
// premultiplied exposed radiance over the opaque image, plus the reactive mask by maximum;
// translucent_composite.slang then lays it over the radiance target. With indirect lighting off a
// surface shows only its emission and NEE, as in the reference.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/lighting.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/path.slang";
import "common/random.slang";
import "common/trace.slang";
import "common/restir_di.slang";

[[vk::push_constant]] ConstantBuffer<VisBufferParams> gParams;

static const uint kMaxRefractionInterfaces = 16;
// Light candidates per RIS estimate (§9.1): reactive pixels get little temporal accumulation, so
// one NEE sample, which picks between a sun and the sky at random, flickers.
static const uint kRisCandidates = 4;
// Reactive value of refracting pixels: their content moves with the scene behind, not the surface.
static const float kRefractionReactive = 0.25;

struct VertexOut
{
    float4 position : SV_Position;
    float4 prevClip : TEXCOORD0;
    nointerpolation uint2 id : TEXCOORD1;
};

struct TranslucentOut
{
    float4 color : SV_Target0; // Premultiplied, exposed.
    float reactive : SV_Target1;
};

// The surface the camera sees at `s`, shaded like a path vertex.
PathVertex primaryVertex(FrameConstants* frame, Surface s)
{
    PathVertex x;
    x.position = s.position;
    x.geometric = s.geometricNormal;
    x.v = -normalize(s.position);
    x.distance = length(s.position);
    x.material = evaluateMaterial(frame, s, 0.0);
    if (dot(x.material.normal, x.v) <= kBsdfMinCos)
    {
        x.material.normal = s.geometricNormal;
    }
    x.lobes = decompose(frame.bsdfLuts, x.material, x.v, false);
    x.cacheable = s.frontFace || (frame.materials[s.material].flags & kMaterialDoubleSided) != 0;
    x.lightProxy = (s.flags & kInstanceLightProxy) != 0;
    x.frontFace = s.frontFace;
    return x;
}

// Direct light `lobes` reflect towards `v` at `p` (§4.3 RIS): kRisCandidates emitter samples, one
// kept in proportion to its unshadowed contribution and traced with one shadow ray.
float3 risDirect(FrameConstants* frame, float3 p, float3 geometric, float3 n, float3 v, BsdfLobes lobes,
                 inout Random random)
{
    float3 kept = float3(0.0);
    float3 keptDirection = float3(0.0);
    float keptDistance = 0.0;
    float wSum = 0.0;
    for (uint i = 0; i < kRisCandidates; ++i)
    {
        uint kind;
        LightSample ls = sampleEmitters(frame, p, float3(random.next(), random.next2()), kind);
        bool behind = dot(ls.direction, geometric) <= 0.0;
        if (!ls.valid || (behind && !transmitsDiffuse(lobes)))
        {
            continue;
        }
        BsdfValue f = evaluateLobes(lobes, n, v, ls.direction);
        float3 contribution = (f.diffuse + f.specular) * ls.value;
        float w = luminance(contribution);
        if (!(w > 0.0) || !isfinite(w))
        {
            continue;
        }
        wSum += w;
        if (random.next() * wSum < w)
        {
            kept = contribution / w;
            keptDirection = ls.direction;
            keptDistance = ls.distance;
        }
    }
    if (!(wSum > 0.0))
    {
        return float3(0.0);
    }
    bool behind = dot(keptDirection, geometric) <= 0.0;
    float3 origin = offsetRayOrigin(p, behind ? -geometric : geometric);
    return kept * (wSum / float(kRisCandidates)) * shadowTransmittance(frame, origin, keptDirection, keptDistance);
}

// Direct light at a path vertex behind the translucent surface: RIS, or with direct lighting off
// its own emission (as vertexDirect).
float3 risVertexDirect(FrameConstants* frame, PathVertex y, inout Random random)
{
    if (!directLightingOn(frame))
    {
        return y.lightProxy ? float3(0.0) : y.material.emission;
    }
    return risDirect(frame, y.position, y.geometric, y.material.normal, y.v, y.lobes, random);
}

// Light `x` reflects towards the camera. Mirror lobes trace their exact reflection, which collects
// emitters by hitting them; NEE covers the rest (as ReSTIR DI and spec_trace split it, §4.3).
float3 reflectedRadiance(FrameConstants* frame, PathVertex x, inout Random random)
{
    float3 radiance = x.lightProxy ? float3(0.0) : x.material.emission;
    PathVertex glossy = x;
    glossy.lobes = routeSpecular(x.lobes, kMirrorRoughness, 2.0, true);
    if (directLightingOn(frame))
    {
        radiance += risDirect(frame, x.position, x.geometric, x.material.normal, x.v, glossy.lobes, random);
    }
    if ((frame.flags & kFrameIndirectLighting) == 0)
    {
        return radiance;
    }
    radiance += vertexIndirect(frame, glossy, 0.0, true, random);
    float nv = dot(x.material.normal, x.v);
    if (baseRoughness(x.lobes) >= kMirrorRoughness || nv <= kBsdfMinCos)
    {
        return radiance;
    }
    BsdfLobes mirror = x.lobes;
    mirror.coatOn = 0.0;
    mirror.sheenOn = 0.0;
    float3 direction = reflect(-x.v, x.material.normal);
    if (dot(direction, x.geometric) <= 0.0)
    {
        return radiance;
    }
    float3 origin = offsetRayOrigin(x.position, x.geometric);
    PathVertex y;
    bool found = traceVertex(frame, origin, direction, 0.0, y);
    float3 reflected = mirrorEmission(frame, origin, direction, found, y);
    if (found)
    {
        reflected += risVertexDirect(frame, y, random) + vertexIndirect(frame, y, 0.0, true, random);
    }
    return radiance + baseSpecularAlbedo(mirror, nv) * reflected;
}

// Light refracted through `x` towards the camera: one path through the dielectric interfaces
// behind it, with Beer-Lambert absorption inside volumes. Thin-walled surfaces transmit without
// bending. The path ends at the first non-transmissive surface, which adds NEE and its indirect
// light, or after kMaxRefractionInterfaces interfaces.
float3 refractedRadiance(FrameConstants* frame, PathVertex x, inout Random random)
{
    float3 direction;
    float3 throughput;
    if (!sampleRefraction(x.lobes, x.material.normal, x.v, random.next2(), direction, throughput))
    {
        return float3(0.0);
    }
    if (x.material.thickness <= 0.0)
    {
        direction = -x.v;
    }
    float3 origin = offsetRayOrigin(x.position, -x.geometric);
    float3 radiance = float3(0.0);
    for (uint i = 0; i < kMaxRefractionInterfaces; ++i)
    {
        PathVertex y;
        bool found = traceVertex(frame, origin, direction, 0.0, y);
        radiance += throughput * mirrorEmission(frame, origin, direction, found, y);
        if (!found)
        {
            break;
        }
        if (!y.frontFace && y.material.thickness > 0.0)
        {
            throughput *= volumeTransmittance(y.material, y.distance);
        }
        if (y.lobes.dielectric <= 0.0)
        {
            radiance += throughput * (risVertexDirect(frame, y, random) + vertexIndirect(frame, y, 0.0, true, random));
            break;
        }
        bool inside = !y.frontFace && y.material.thickness > 0.0;
        BsdfSample bs = sampleBsdf(frame.bsdfLuts, y.material, y.v, float3(random.next(), random.next2()), inside);
        if (bs.pdf <= 0.0 || all(bs.weight <= 0.0))
        {
            break;
        }
        direction = bs.direction;
        if (bs.transmitted && y.material.thickness <= 0.0)
        {
            direction = -y.v;
        }
        throughput *= bs.weight;
        bool behind = dot(direction, y.geometric) < 0.0;
        origin = offsetRayOrigin(y.position, behind ? -y.geometric : y.geometric);
    }
    return radiance;
}

[shader("fragment")]
TranslucentOut translucentMain(VertexOut vertex, uint triangle : SV_PrimitiveID)
{
    FrameConstants* frame = gParams.frame;
    uint2 pixel = uint2(vertex.position.xy);
    Surface s = visBufferSurface(frame, uint2(vertex.id.x, vertex.id.y | triangle), pixel);
    PathVertex x = primaryVertex(frame, s);
    Random random = Random(pixel, frame.frameIndex, 12);
    float3 radiance = reflectedRadiance(frame, x, random);
    bool refracts = x.lobes.dielectric > 0.0 && (frame.flags & kFrameIndirectLighting) != 0;
    if (refracts)
    {
        radiance += refractedRadiance(frame, x, random);
    }
    bool blend = (frame.materials[s.material].flags & kMaterialAlphaModeMask) == kAlphaModeBlend;
    float alpha = blend ? x.material.alpha : 1.0;
    TranslucentOut result;
    result.color = all(isfinite(radiance)) ? float4(radiance * (alpha * frame.exposure), alpha) : float4(0.0);
    result.reactive = max(blend ? alpha : 0.0, refracts ? kRefractionReactive : 0.0);
    return result;
}
