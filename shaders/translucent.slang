// SPDX-License-Identifier: Apache-2.0
// Translucency (docs/rendering.md §9.1, §9.2). Blended and transmissive instances skip the
// VisBuffer in the real-time modes. After the opaque radiance is resolved, the translucent prepass
// writes the nearest refracting surface of each pixel, which translucentResolveMain shades once;
// blended instances are then drawn back to front with the VisBuffer task and mesh stages and
// translucentMain, tested against the opaque and refracting depth. Each surface is shaded in full:
// RIS direct light, the radiance cache and one reflection ray for the reflected light, and for
// transmissive materials one refracted path through up to kMaxRefractionInterfaces interfaces and
// a terminal ray, with NEE at each interface it crosses and MIS against the emitters it hits, as
// in the reference. Output is premultiplied exposed radiance over the opaque image, plus the
// reactive mask by maximum; translucent_composite.slang then lays it over the radiance target.
// With indirect lighting off a surface shows only its emission and NEE, as in the reference.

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
import "common/mirror_lights.slang";
import "common/path.slang";
import "common/random.slang";
import "common/trace.slang";
import "common/restir_di.slang";

[[vk::push_constant]] ConstantBuffer<VisBufferParams> gParams;
[[vk::push_constant]] ConstantBuffer<TranslucentResolveParams> gResolve;

// Light candidates per RIS estimate (§9.1): reactive pixels get little temporal accumulation, so
// one NEE sample, which picks between a sun and the sky at random, flickers.
static const uint kRisCandidates = 4;
// Reactive value of refracting pixels: their content moves with the scene behind, not the surface.
static const float kRefractionReactive = 0.25;
// From this perceptual roughness on, refracting pixels are traced at half rate (§9.2).
static const float kHalfRateRoughness = 0.2;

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
    x.v = directionToViewer(frame, s.position);
    x.distance = viewDistance(frame, s.position);
    x.vertexScale = s.vertexScale;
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
float3 risDirect(FrameConstants* frame, float3 p, float vertexScale, float3 geometric, float3 n, float3 v,
                 BsdfLobes lobes, inout Random random)
{
    float3 kept = float3(0.0);
    float3 keptDirection = float3(0.0);
    float keptDistance = 0.0;
    uint keptMirrors = kNoMirrorLight;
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
            keptMirrors = ls.mirrorLight;
        }
    }
    if (!(wSum > 0.0))
    {
        return float3(0.0);
    }
    bool behind = dot(keptDirection, geometric) <= 0.0;
    float3 origin = offsetRayOrigin(p, behind ? -geometric : geometric, vertexScale);
    float4 ray = rayToEnd(origin, p, keptDirection, keptDistance);
    return kept * (wSum / float(kRisCandidates)) *
           shadowTransmittance(frame, origin, ray.xyz, ray.w, keptMirrors);
}

// NEE at a dielectric interface `y` of the refracted path (§9.2): one emitter sample, through the
// rough refraction lobe where the path leaves a volume and through reflection where it meets an
// interface from outside. Its shadow ray stops at transmissive surfaces: light through further
// glass is the BSDF path's (mirrorEmission), which this sample MIS-weights against, never both.
// Emissive triangles stay the BSDF path's (weight 1): a hit carries no triangle to weight.
float3 interfaceDirect(FrameConstants* frame, PathVertex y, BsdfLobes lobes, bool inside, inout Random random)
{
    uint kind;
    LightSample ls = sampleEmitters(frame, y.position, float3(random.next(), random.next2()), kind);
    bool behind = dot(ls.direction, y.geometric) <= 0.0;
    if (!ls.valid || kind == kEmitterTriangle || behind != inside)
    {
        return float3(0.0);
    }
    float3 n = y.material.normal;
    BsdfValue f = evaluateLobes(lobes, n, y.v, ls.direction);
    float3 contribution = (f.diffuse + f.specular) * ls.value;
    float3 origin = offsetRayOrigin(y.position, behind ? -y.geometric : y.geometric, y.vertexScale);
    float4 ray = rayToEnd(origin, y.position, ls.direction, ls.distance);
    if (!any(contribution > 0.0) ||
        !segmentClear(frame, origin, ray.xyz, ray.w, kTlasMaskOpaque | kTlasMaskTransmissive, ls.mirrorLight))
    {
        return float3(0.0);
    }
    // The path always traces its BSDF sample on (the terminal ray past the last interface).
    float w = ls.pdf > 0.0 ? powerHeuristic(ls.pdf, lobesPdf(lobes, n, y.v, ls.direction)) : 1.0;
    return contribution * w;
}

// Light vertex `v` reflects towards `v.v`: `base` (its emission where no ray collects it), RIS
// direct light and, with `indirect`, the radiance cache plus its reflection ray (vertexIndirect).
float3 shadeVertex(FrameConstants* frame, PathVertex v, float3 base, bool indirect, inout Random random)
{
    float3 radiance = base;
    if (directLightingOn(frame))
    {
        radiance += risDirect(frame, v.position, v.vertexScale, v.geometric, v.material.normal, v.v, v.lobes, random);
    }
    if (indirect)
    {
        radiance += vertexIndirect(frame, v, 0.0, 0.0, random);
    }
    return radiance;
}

// Refraction anchor (TranslucentResolveParams::anchor): `position` (camera-relative) in the object
// space of `instance`, which moves with it, and the instance + 1, negated with `self`.
// normalToWorld is the inverse transpose of objectToWorld's 3x3. A path that leaves the scene
// anchors on its direction (kSkyAnchor), which the camera's translation does not move.
float4 refractionAnchor(FrameConstants* frame, uint instance, float3 position, bool self)
{
    InstanceRecord record = frame.instances[instance];
    float3x4 m = record.objectToWorld;
    float3 local = mul(transpose(record.normalToWorld), position - float3(m[0][3], m[1][3], m[2][3]));
    return float4(local, (self ? -1.0 : 1.0) * float(record.historyId + 1));
}

static const uint kChainSurface = 0;    // x itself; no ray.
static const uint kChainMirror = 1;     // Mirror lobes trace their exact reflection: one segment.
static const uint kChainRefraction = 2; // Paths through the dielectric interfaces behind x.
// Alpha-blended surfaces one chain may pass through on top of its interfaces.
static const uint kMaxBlendPasses = 4;

// Light x sends towards the camera, as three chains of segments. Mirror lobes trace their exact
// reflection, which collects emitters by hitting them; NEE covers the rest (as ReSTIR DI and
// spec_trace split it, §4.3). The refracted path crosses dielectric interfaces with Beer-Lambert
// absorption inside volumes; thin-walled surfaces transmit without bending. Both rays end at the
// first surface they shade (for refraction the first non-transmissive one, or the terminal ray's
// hit past kMaxRefractionInterfaces interfaces), or on Russian roulette. The chains share one shadeVertex and one traceVertex
// call site: drivers inline every call, and with a site per chain the GPU-assisted validation
// build of this pipeline took a minute and GiBs of host memory to compile (#44).
// `reflection`: the surface and mirror chains' share, which the translucent denoiser leaves
// unfiltered. `pathRoughness`: the roughest interface the refracted path crossed, x's included,
// which the denoiser filters by: smooth glass showing rough glass behind it is as noisy as the
// rough glass. `anchor`: the first vertex past x on the refracted path that is not a delta
// interface (refractionAnchor), where the image x shows through delta interfaces sits; 0 for none.
float3 translucentRadiance(FrameConstants* frame, PathVertex x, inout Random random,
                           out float3 reflection, out float pathRoughness, out float4 anchor)
{
    pathRoughness = baseRoughness(x.lobes);
    reflection = float3(0.0);
    anchor = float4(0.0);
    bool indirect = (frame.flags & kFrameIndirectLighting) != 0;
    float nv = dot(x.material.normal, x.v);
    float3 radiance = float3(0.0);
    // Ultra (§9.2): dispersive glass takes one refracted path per channel, rough glass four.
    uint refractionPaths = 1;
    bool dispersive = false;
    if ((frame.flags & kFrameUltraTransmission) != 0 && x.lobes.dielectric > 0.0)
    {
        dispersive = x.material.dispersion > 0.0;
        refractionPaths = dispersive ? 3 : (x.lobes.deltaDielectric ? 1 : 4);
    }
    [loop]
    for (uint chain = kChainSurface; chain < kChainRefraction + refractionPaths; ++chain)
    {
        PathVertex v = x;
        float3 base = x.lightProxy ? float3(0.0) : x.material.emission;
        bool vIndirect = indirect;
        float3 scale = float3(1.0);
        float3 throughput = float3(1.0);
        float3 origin = float3(0.0);
        float3 direction = float3(0.0);
        uint segments = 0;
        uint channel = kAllChannels;
        if (chain == kChainSurface)
        {
            v.lobes = routeSpecular(x.lobes, kMirrorRoughness, 2.0, true);
        }
        else if (!indirect)
        {
            break;
        }
        else if (chain == kChainMirror)
        {
            direction = reflect(-x.v, x.material.normal);
            if (baseRoughness(x.lobes) >= kMirrorRoughness || nv <= kBsdfMinCos || dot(direction, x.geometric) <= 0.0)
            {
                continue;
            }
            BsdfLobes mirror = x.lobes;
            mirror.coatOn = 0.0;
            mirror.sheenOn = 0.0;
            scale = baseSpecularAlbedo(mirror, nv);
            origin = offsetRayOrigin(x.position, x.geometric, x.vertexScale);
            segments = 1;
        }
        else
        {
            BsdfLobes lobes = x.lobes;
            scale = float3(1.0 / float(refractionPaths));
            if (dispersive)
            {
                // One channel per path, refracted with that channel's IOR.
                channel = chain - kChainRefraction;
                MaterialSample m = x.material;
                m.ior = channelIor(m, channel);
                lobes = decompose(frame.bsdfLuts, m, x.v, false);
                scale = float3(0.0);
                scale[channel] = 1.0;
            }
            if (!(lobes.dielectric > 0.0) ||
                !sampleRefraction(lobes, x.material.normal, x.v, random.next2(), direction, throughput))
            {
                continue;
            }
            if (x.material.thickness <= 0.0)
            {
                direction = -x.v;
            }
            origin = offsetRayOrigin(x.position, -x.geometric, x.vertexScale);
            segments = kMaxRefractionInterfaces + 1;
        }
        float3 sum = float3(0.0);
        bool shade = segments == 0;
        // Until the anchor is found, along the more probable branch of each delta interface only:
        // the image the surface shows, not a stray reflection (that pixel gets none).
        bool anchoring = chain == kChainRefraction;
        float bsdfPdf = 0.0; // Of `direction`, where NEE sampled its lights too (mirrorEmission).
        uint passes = 0;     // Alpha-blended surfaces passed through, which add segments.
        for (uint i = 0; i < segments; ++i)
        {
            PathVertex y;
            uint interfaces = i - passes;
            bool terminal = chain >= kChainRefraction && interfaces == kMaxRefractionInterfaces;
            uint mask = terminal ? kRayMaskAll & ~kTlasMaskTransmissive : kRayMaskAll;
            bool found = traceVertex(frame, origin, direction, 0.0, mask, y);
            y.mirrorSide = y.mirrorSide && bsdfPdf > 0.0;
            sum += throughput * mirrorEmission(frame, origin, direction, found, y, bsdfPdf);
            if (anchoring && !found)
            {
                anchor = float4(direction, kSkyAnchor);
            }
            if (!found)
            {
                break;
            }
            // Alpha-blended surfaces pass with probability 1 - alpha, as in the reference (§9.1):
            // shaded as opaque, the alpha vase behind the glass sphere of gallery_glass went dark.
            // The surface anchors either way, so the history follows one image, not a coin flip.
            uint record = frame.instances[y.instance].material;
            if ((frame.materials[record].flags & kMaterialAlphaModeMask) == kAlphaModeBlend &&
                passes < kMaxBlendPasses && random.next() >= y.material.alpha)
            {
                if (anchoring)
                {
                    anchor = refractionAnchor(frame, y.instance, y.position, false);
                    anchoring = false;
                }
                ++passes;
                ++segments;
                origin = offsetRayOrigin(y.position, -y.geometric, y.vertexScale);
                continue;
            }
            if (channel != kAllChannels && y.material.dispersion > 0.0 && y.lobes.dielectric > 0.0)
            {
                y.material.ior = channelIor(y.material, channel);
                y.lobes = decompose(frame.bsdfLuts, y.material, y.v, false);
            }
            if (anchoring && !(y.lobes.dielectric > 0.0 && y.lobes.deltaDielectric))
            {
                anchor = refractionAnchor(frame, y.instance, y.position, false);
                anchoring = false;
            }
            if (chain >= kChainRefraction && !y.frontFace && y.material.thickness > 0.0)
            {
                throughput *= volumeTransmittance(y.material, y.distance);
            }
            if (chain == kChainMirror || terminal || y.lobes.dielectric <= 0.0)
            {
                v = y;
                base = directLightingOn(frame) || y.lightProxy ? float3(0.0) : y.material.emission;
                vIndirect = true;
                shade = true;
                break;
            }
            bool inside = !y.frontFace && y.material.thickness > 0.0;
            // Delta (mirror-smooth) interfaces have no NEE: the BSDF path collects their lights alone.
            bool rough = directLightingOn(frame) && !y.lobes.deltaDielectric;
            if (rough)
            {
                BsdfLobes lobes = inside ? decompose(frame.bsdfLuts, y.material, y.v, true) : y.lobes;
                sum += throughput * interfaceDirect(frame, y, lobes, inside, random);
            }
            BsdfSample bs = sampleBsdf(frame.bsdfLuts, y.material, y.v, float3(random.next(), random.next2()), inside);
            if (bs.pdf <= 0.0 || all(bs.weight <= 0.0))
            {
                break;
            }
            direction = bs.direction;
            pathRoughness = y.lobes.deltaDielectric ? pathRoughness : max(pathRoughness, baseRoughness(y.lobes));
            // NEE cannot produce the thin-walled straight-through direction: weight 1.
            bsdfPdf = rough ? bs.pdf : 0.0;
            if (bs.transmitted && y.material.thickness <= 0.0)
            {
                direction = -y.v;
                bsdfPdf = 0.0;
            }
            throughput *= bs.weight;
            anchoring = anchoring && !(bs.delta && bs.pdf < 0.5);
            // No roulette before the anchor: it would leave pixels without one at random.
            if (!anchoring && interfaces + 1 >= kRefractionRouletteInterface)
            {
                float survive = saturate(max(throughput.x, max(throughput.y, throughput.z)));
                if (random.next() >= survive)
                {
                    break;
                }
                throughput /= survive;
            }
            bool behind = dot(direction, y.geometric) < 0.0;
            origin = offsetRayOrigin(y.position, behind ? -y.geometric : y.geometric, y.vertexScale);
        }
        if (shade)
        {
            sum += throughput * shadeVertex(frame, v, base, vIndirect, random);
        }
        radiance += scale * sum;
        reflection += chain >= kChainRefraction ? float3(0.0) : scale * sum;
    }
    return radiance;
}

[shader("fragment")]
TranslucentOut translucentMain(VertexOut vertex, uint triangle : SV_PrimitiveID)
{
    FrameConstants* frame = gParams.frame;
    uint2 pixel = uint2(vertex.position.xy);
    uint2 vis = uint2(vertex.id.x, vertex.id.y | triangle);
    Surface s = visBufferSurface(frame, vis, pixel);
    PathVertex x = primaryVertex(frame, s);
    // The packed instance/meshlet/triangle identity separates overlapping blended layers.
    uint layer = pcgHash(vis.x ^ pcgHash(vis.y));
    Random random = Random(pixel, frame.frameIndex ^ layer, kRandomTranslucentBlend);
    float3 reflection;
    float pathRoughness;
    float4 anchor;
    float3 radiance = translucentRadiance(frame, x, random, reflection, pathRoughness, anchor);
    bool refracts = x.lobes.dielectric > 0.0 && (frame.flags & kFrameIndirectLighting) != 0;
    bool blend = (frame.materials[s.material].flags & kMaterialAlphaModeMask) == kAlphaModeBlend;
    float alpha = blend ? x.material.alpha : 1.0;
    TranslucentOut result;
    // The target is Rgba16Float: a rare bright sample above its range would store +inf.
    float3 exposed = min(radiance * (alpha * frame.exposure), float3(6e4));
    result.color = all(isfinite(radiance)) ? float4(exposed, alpha) : float4(0.0);
    result.reactive = max(blend ? alpha : 0.0, refracts ? kRefractionReactive : 0.0);
    return result;
}

// The nearest refracting surface of each pixel, from the translucent prepass (§9.2), shaded once:
// no overdraw of glass behind glass and no helper lanes tracing rays. Pixels without one clear
// the layer, which the forward pass then blends over. The guide feeds translucent_denoise.slang.
// A non-finite sample counts as untraced, like the half-rate pixels.
[shader("compute")]
[numthreads(8, 8, 1)]
void translucentResolveMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gResolve.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent))
    {
        return;
    }
    uint2 vis = gStorageTexturesUint[gResolve.visibility][pixel].xy;
    if (vis.x == kInvalidInstance)
    {
        gStorageTextures[gResolve.translucent][pixel] = float4(0.0);
        gStorageTextures[gResolve.reflection][pixel] = float4(0.0);
        gStorageTextures[gResolve.anchor][pixel] = float4(0.0);
        return;
    }
    Surface surface = visBufferSurface(frame, vis, pixel);
    writeTextureFeedback(frame, gResolve.feedback, surface, pixel);
    PathVertex x = primaryVertex(frame, surface);
    float roughness = baseRoughness(x.lobes);
    // Rough glass shows its own surface: the anchor is x, which the surface motion tracks.
    float4 selfAnchor = refractionAnchor(frame, vis.x, x.position, true);
    // Rough glass traces half its pixels per frame, on an alternating checkerboard; the
    // translucent denoiser fills the others (alpha 0 marks them).
    if (roughness >= kHalfRateRoughness && ((pixel.x + pixel.y + frame.frameIndex) & 1u) != 0)
    {
        gStorageTextures[gResolve.guide][pixel] = float4(x.material.normal, roughness);
        gStorageTextures[gResolve.anchor][pixel] = selfAnchor;
        gStorageTextures[gResolve.translucent][pixel] = float4(0.0);
        gStorageTextures[gResolve.reflection][pixel] = float4(0.0);
        return;
    }
    Random random = Random(pixel, frame.frameIndex, kRandomTranslucentResolve);
    float3 reflection;
    float pathRoughness;
    float4 anchor;
    float3 radiance = translucentRadiance(frame, x, random, reflection, pathRoughness, anchor);
    gStorageTextures[gResolve.guide][pixel] = float4(x.material.normal, pathRoughness);
    gStorageTextures[gResolve.anchor][pixel] = x.lobes.deltaDielectric ? anchor : selfAnchor;
    // The targets are Rgba16Float: a rare bright sample above their range would store +inf.
    if (!all(isfinite(radiance)))
    {
        gStorageTextures[gResolve.translucent][pixel] = float4(0.0);
        gStorageTextures[gResolve.reflection][pixel] = float4(0.0);
        return;
    }
    float3 refraction = max(radiance - reflection, float3(0.0));
    gStorageTextures[gResolve.translucent][pixel] = float4(min(refraction * frame.exposure, float3(6e4)), 1.0);
    gStorageTextures[gResolve.reflection][pixel] = float4(min(reflection * frame.exposure, float3(6e4)), 1.0);
}
