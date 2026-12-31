// SPDX-License-Identifier: Apache-2.0
// Translucency (docs/rendering.md §9.1, §9.2). Blended and transmissive instances skip the
// VisBuffer in the real-time modes. After the opaque radiance is resolved, the translucent prepass
// writes the nearest refracting surface of each pixel, which translucentResolveMain shades once;
// blended instances are then drawn back to front with the VisBuffer mesh stage and
// translucentMain, tested against the opaque and refracting depth. Each surface is shaded in full:
// RIS direct light, the radiance cache and one reflection ray for the reflected light, and for
// transmissive materials one refracted path through up to kMaxRefractionInterfaces interfaces and
// a terminal ray, with NEE at each interface it crosses and MIS against the emitters it hits, as
// in the reference. Output is premultiplied exposed radiance over the opaque image, plus the
// reactive mask by maximum; translucent_composite.slang then lays it over the radiance target.
// Beside a lighting grid the pass runs on the grid's pixels, and its chains go on through other
// glass (docs/rendering.md §6.4).
// With indirect lighting off a surface shows only its emission and NEE, as in the reference.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/environment.slang";
import "common/geometry.slang";
import "common/glass_paths.slang";
import "common/lighting.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/mirror_lights.slang";
import "common/path.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/trace.slang";
import "common/restir_di.slang";
import "common/restir_di_candidates.slang";
import "common/seen_light.slang";

[[vk::push_constant]] ConstantBuffer<VisBufferParams> gParams;
[[vk::push_constant]] ConstantBuffer<TranslucentResolveParams> gResolve;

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

// Direct light `x` reflects towards `x.v`: one RIS estimate, traced with one shadow ray. With the light tiles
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
    RisLight ris = RisLight();
    for (uint i = 0; i < kRisCandidates && mix.directional + mix.sky + mix.finite > 0.0; ++i)
    {
        uint kind;
        LightSample ls = sampleEmitters(frame, mix, x.position, float3(random.next(), random.next2()), kind);
        if (ls.valid && (dot(ls.direction, x.geometric) > 0.0 || transmitsDiffuse(x.lobes)))
        {
            BsdfValue f = evaluateLobes(x.lobes, n, x.v, ls.direction);
            ris.add(ls, (f.diffuse + f.specular) * ls.value, random);
        }
    }
    float3 unshadowed = ris.weightSum > 0.0 ? ris.unshadowed() : float3(0.0);
    float3 direction = ris.direction;
    float distance = ris.distance;
    uint mirrorLight = ris.mirrorLight;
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
        for (uint i = 0; i < lightCandidates; ++i)
        {
            uint tile = min(uint(random.next() * float(kDiTileCount)), kDiTileCount - 1);
            addLightCandidate(frame, tiles, r, tile, float(lightCandidates * kDiCandidateDraws), 0.0, stream, random);
        }
        float finite = stream.weightSum;
        float other = luminance(unshadowed);
        if (random.next() * (finite + other) < finite)
        {
            DiReservoir winner = stream.finish();
            DiEval e = evaluateSample(frame, winner.sample, r);
            unshadowed = e.value * (boundedWeight(frame, winner, e) * (finite + other) / finite);
            direction = e.direction;
            distance = e.distance;
            mirrorLight = kNoMirrorLight;
        }
        else
        {
            unshadowed *= (finite + other) / max(other, 1e-30);
        }
    }
    if (!any(unshadowed > 0.0))
    {
        return float3(0.0);
    }
    bool behind = dot(direction, x.geometric) <= 0.0;
    float3 origin = offsetRayOrigin(x.position, behind ? -x.geometric : x.geometric, x.vertexScale);
    float4 ray = rayToEnd(origin, x.position, direction, distance);
    return unshadowed * shadowTransmittance(frame, origin, ray.xyz, ray.w, mirrorLight);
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
static const uint kChainGlint = 3;      // Of a steady path: one reflection at an interface on its way (Glint).
static const uint kChainHighlight = 4;  // The lamps at the same interface, where Highlight has them.
// kMaxRefractionInterfaces of the paths that a network filters: what is behind more glass is faint, but whole groups of
// threads wait for it.
static const uint kNetworkInterfaces = 8;
static const uint kNetworkReflectedInterfaces = 4;
static const uint kShareReflection = 0; // The first two.
static const uint kShareRefraction = 1;
static const uint kShareAll = 2;
// Alpha-blended surfaces one chain may pass through on top of its interfaces.
static const uint kMaxBlendPasses = 4;

// Light x sends towards the camera, as three chains of segments. Mirror lobes trace their exact
// reflection, which collects emitters by hitting them; NEE covers the rest (as ReSTIR DI and
// spec_trace split it, §4.3). The refracted path crosses dielectric interfaces with Beer-Lambert
// absorption inside volumes; thin-walled surfaces transmit without bending. Both rays end at the
// first surface they shade (for refraction the first non-transmissive one, or the terminal ray's
// hit past kMaxRefractionInterfaces interfaces), or on Russian roulette. The chains share one shadeVertex and one
// traceVertex call site: drivers inline every call, and with a site per chain the GPU-assisted validation
// build of this pipeline took a minute and GiBs of host memory to compile (#44).
// `reflection`: the surface and mirror chains' share, which the translucent denoiser leaves
// unfiltered. `pathRoughness`: the roughest interface the refracted path crossed, x's included,
// which the denoiser filters by: smooth glass showing rough glass behind it is as noisy as the
// rough glass. `anchor`: the first vertex past x on the refracted path that is not a delta
// interface (refractionAnchor), where the image x shows through delta interfaces sits; 0 for none.
// `moving`: the chains met an instance that moved since the previous frame.
// `share`: which of the chains to follow; the result holds only theirs.
// `turn`: where the lamps in curved glass are highlights, what else it reflects is faint; the mirror chain and the
// glint take turns, each at twice its light.
// `through`, `place`: beside a lighting grid the refracted path follows the more probable branch of every smooth
// interface alone, so that the glass shows an image without noise, and where the opaque image of the frame has the
// surface it ends on (seenInFrame), it leaves that surface's light out: `through` of what is at pixel `place` is to be
// added. A negative place: none; `shown` then has the albedo of what is there, for a network that denoises.
// With a network the pixel of a block that follows the reflections follows that path once more, for those on its way
// (Glint): next to pixels without any, whole groups of threads waited for them.
float3 translucentRadiance(FrameConstants* frame, OpaqueImage image, SeenLight seen, DiTileSample* tiles,
                           PathVertex x, float highlightAlpha, uint turn, uint share, bool reconstructed, bool ultra,
                           inout Random random, out float3 reflection, out float pathRoughness,
                           out float4 anchor, out bool moving, out float3 through, out float2 place,
                           out float3 shown)
{
    bool sparse = reconstructed && share == kShareReflection; // One pixel of a block, for all reflections.
    bool steady = (share == kShareRefraction || sparse) && image.frame != nullptr;
    through = float3(0.0);
    place = float2(-1.0);
    shown = float3(1.0);
    moving = false;
    pathRoughness = baseRoughness(x.lobes);
    reflection = float3(0.0);
    anchor = float4(0.0);
    bool indirect = (frame.flags & kFrameIndirectLighting) != 0;
    float nv = dot(x.material.normal, x.v);
    float3 radiance = float3(0.0);
    // Ultra (§9.2): dispersive glass takes one refracted path per channel, rough glass four.
    uint refractionPaths = 1;
    bool dispersive = false;
    if (ultra && x.lobes.dielectric > 0.0)
    {
        dispersive = x.material.dispersion > 0.0;
        refractionPaths = dispersive ? 3 : (x.lobes.deltaDielectric ? 1 : 4);
    }
    steady = steady && refractionPaths == 1;
    // Beside a lighting grid reflections show what is behind other glass, too: shaded as a surface it is black.
    bool follows = image.frame != nullptr;
    bool turns = follows && !reconstructed; // Else each block draws the pixel that traces.
    float turnShare = turns ? 2.0 : 1.0;
    bool highlights =
        follows && highlightAlpha >= kHighlightAlpha && x.lobes.deltaDielectric && directLightingOn(frame);
    Glint glint = {};
    uint most = !reconstructed               ? kMaxRefractionInterfaces
                : share == kShareRefraction ? kNetworkInterfaces
                                            : kNetworkReflectedInterfaces;
    uint firstChain = share == kShareRefraction ? kChainRefraction : kChainSurface;
    uint endChain = kChainRefraction + refractionPaths;
    if (steady)
    {
        bool glints = share == kShareReflection || !reconstructed;
        endChain = !glints ? kChainGlint : highlights ? kChainHighlight + 1 : kChainHighlight;
    }
    else if (share == kShareReflection)
    {
        endChain = kChainRefraction;
    }
    [loop]
    for (uint chain = firstChain; chain < endChain; ++chain)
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
        bool highlight = highlights && (chain == kChainSurface || (steady && chain == kChainHighlight));
        if (highlight && chain == kChainSurface)
        {
            if (nv <= kBsdfMinCos)
            {
                continue;
            }
            setHighlight(frame, v, x.material.ior, highlightAlpha);
            vIndirect = false;
        }
        else if (chain == kChainSurface)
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
            if (turns && (turn & 1) != 0)
            {
                continue;
            }
            scale = baseSpecularAlbedo(mirror, nv) * turnShare;
            origin = offsetRayOrigin(x.position, x.geometric, x.vertexScale);
            segments = follows ? most + 1 : 1;
        }
        else if (steady && chain == kChainGlint)
        {
            if (glint.sum <= 0.0)
            {
                break;
            }
            if (turns && (turn & 1) == 0)
            {
                continue;
            }
            scale = float3(turnShare);
            direction = glint.direction;
            origin = glint.origin;
            throughput = glint.throughput * (glint.sum / max(luminance(glint.throughput), 1e-12));
            segments = most + 1;
        }
        else if (highlight)
        {
            if (glint.sum <= 0.0)
            {
                break;
            }
            v.position = glint.position;
            v.geometric = glint.geometric;
            v.v = glint.v;
            v.vertexScale = glint.vertexScale;
            v.material.normal = glint.normal;
            setHighlight(frame, v, glint.ior, highlightAlpha);
            // Of the interface's light the lobe has the Fresnel share itself.
            throughput = glint.throughput * (glint.sum / max(luminance(glint.throughput), 1e-12)) / glint.reflectance;
            base = float3(0.0);
            vIndirect = false;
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
            segments = most + 1;
        }
        // A glint starts with the little light that it stands for, of which roulette left one path in many.
        float first = steady && chain == kChainGlint ? max(throughput.x, max(throughput.y, throughput.z)) : 1.0;
        float3 sum = float3(0.0);
        bool shade = segments == 0;
        // Until the anchor is found, along the more probable branch of each delta interface only:
        // the image the surface shows, not a stray reflection (that pixel gets none).
        bool anchoring = chain == kChainRefraction;
        bool main = steady && chain == kChainRefraction;
        float bsdfPdf = 0.0; // Of `direction`, where NEE sampled its lights too (mirrorEmission).
        // The volume the path is in. Bottles and jars hold opaque things, which end it there.
        bool filled = chain >= kChainRefraction && x.material.thickness > 0.0;
        MaterialSample volume = x.material;
        if (steady && chain == kChainGlint)
        {
            filled = glint.filled;
            volume = glint.volume;
        }
        // Until the path is reflected again, the highlight has the lamps it meets.
        bool lit = highlights && (chain == kChainMirror || chain == kChainGlint);
        uint passes = 0;     // Alpha-blended surfaces passed through, which add segments.
        for (uint i = 0; i < segments; ++i)
        {
            PathVertex y;
            uint interfaces = i - passes;
            bool terminal = (chain >= kChainRefraction || follows) && interfaces == most;
            uint mask = terminal ? kRayMaskAll & ~kTlasMaskTransmissive : kRayMaskAll;
            bool found = traceVertex(frame, origin, direction, 0.0, mask, y);
            y.mirrorSide = y.mirrorSide && bsdfPdf > 0.0;
            moving = moving || (found && movingInstance(frame, y.instance));
            bool opaqueEnd = found && (terminal || y.lobes.dielectric <= 0.0) &&
                             (frame.materials[frame.instances[y.instance].material].flags & kMaterialAlphaModeMask) !=
                                 kAlphaModeBlend;
            if (opaqueEnd && filled)
            {
                throughput *= volumeTransmittance(volume, y.distance);
            }
            if (main && opaqueEnd && seenInFrame(image, y, place))
            {
                if (anchoring)
                {
                    anchor = refractionAnchor(frame, y.instance, y.position, false);
                }
                through = scale * throughput;
                break;
            }
            if (main && !found && skyInFrame(image, direction, place))
            {
                through = scale * throughput;
                break;
            }
            if (!lit)
            {
                sum += throughput * mirrorEmission(frame, origin, direction, found, y, bsdfPdf);
            }
            else if (!found)
            {
                sum += throughput * environmentRadiance(frame, direction);
            }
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
            if ((chain >= kChainRefraction || follows) && !y.frontFace && y.material.thickness > 0.0)
            {
                throughput *= volumeTransmittance(y.material, y.distance);
            }
            if ((chain == kChainMirror && !follows) || terminal || y.lobes.dielectric <= 0.0)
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
            // A steady path goes through every smooth interface that does not reflect all light, at its share.
            // So does a reflection, whose own ones are taken to be as bright: picked at random they were dots.
            bool straight = (main || (follows && refractionPaths == 1)) && y.lobes.deltaDielectric;
            float pick = straight ? y.lobes.probDiffuse + y.lobes.probReflect + 0.99999 * y.lobes.probDielectric
                                  : random.next();
            BsdfSample bs = sampleBsdf(frame.bsdfLuts, y.material, y.v, float3(pick, random.next2()), inside);
            if (main && straight && bs.transmitted)
            {
                float3 reflected = throughput * (y.lobes.probDielectric - bs.pdf);
                float weight = luminance(reflected);
                glint.sum += weight;
                if (random.next() * glint.sum < weight)
                {
                    glint.origin = offsetRayOrigin(y.position, y.geometric, y.vertexScale);
                    glint.direction = reflect(-y.v, y.material.normal);
                    glint.throughput = reflected;
                    glint.filled = filled;
                    glint.volume = volume;
                    glint.position = y.position;
                    glint.geometric = y.geometric;
                    glint.normal = y.material.normal;
                    glint.v = y.v;
                    glint.vertexScale = y.vertexScale;
                    glint.ior = y.material.ior;
                    glint.reflectance = max(y.lobes.probDielectric - bs.pdf, 1e-4);
                }
            }
            throughput *= main && straight ? bs.pdf : 1.0;
            if (bs.pdf <= 0.0 || all(bs.weight <= 0.0))
            {
                break;
            }
            direction = bs.direction;
            lit = lit && bs.transmitted;
            pathRoughness = y.lobes.deltaDielectric ? pathRoughness : max(pathRoughness, baseRoughness(y.lobes));
            // NEE cannot produce the thin-walled straight-through direction: weight 1.
            bsdfPdf = rough ? bs.pdf : 0.0;
            if (bs.transmitted && y.material.thickness <= 0.0)
            {
                direction = -y.v;
                bsdfPdf = 0.0;
            }
            throughput *= bs.weight;
            anchoring = anchoring && (straight || !(bs.delta && bs.pdf < 0.5));
            // No roulette before the anchor: it would leave pixels without one at random.
            if (!anchoring && interfaces + 1 >= kRefractionRouletteInterface)
            {
                float survive = saturate(max(throughput.x, max(throughput.y, throughput.z)) / first);
                if (random.next() >= survive)
                {
                    break;
                }
                throughput /= survive;
            }
            if (bs.transmitted)
            {
                filled = y.frontFace && y.material.thickness > 0.0;
                volume = y.material;
            }
            bool behind = dot(direction, y.geometric) < 0.0;
            origin = offsetRayOrigin(y.position, behind ? -y.geometric : y.geometric, y.vertexScale);
        }
        if (main && sparse)
        {
            continue; // Each pixel follows this path itself.
        }
        float3 known;
        if (shade && segments > 0 && seenLight(frame, seen, v, known))
        {
            sum += throughput * known;
        }
        else if (shade)
        {
            sum += throughput * shadeVertex(frame, tiles, v, base, vIndirect, highlight, random);
        }
        if (main && shade)
        {
            shown = saturate(throughput * (v.material.baseColor));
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
    bool moving;
    float3 through;
    float2 place;
    float3 shown;
    OpaqueImage none = {};
    SeenLight unseen = {};
    float3 radiance =
        translucentRadiance(frame, none, unseen, nullptr, x, 0.0, 0, kShareAll, false,
                                          (frame.flags & kFrameUltraTransmission) != 0, random, reflection,
                            pathRoughness, anchor, moving, through, place, shown);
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

// Of the glass in block `cell`, the pixel that follows the reflections for all of it, and how many it
// stands for. Drawn anew each time: a network takes noise that repeats from block to block for detail.
bool pickGlass(uint2 cell, out uint2 pixel, out float weight)
{
    FrameConstants* frame = gResolve.frame;
    Random random = Random(cell, frame.frameIndex, kRandomGlassPixel);
    pixel = cell * gResolve.block;
    weight = 0.0;
    for (uint i = 0; i < gResolve.block * gResolve.block; ++i)
    {
        uint2 p = cell * gResolve.block + uint2(i % gResolve.block, i / gResolve.block);
        if (all(p < frame.extent) && gStorageTexturesUint[gResolve.visibility][p].x != kInvalidInstance)
        {
            weight += 1.0;
            pixel = random.next() * weight < 1.0 ? p : pixel;
        }
    }
    return weight > 0.0;
}

// The nearest refracting surface of each pixel, from the translucent prepass (§9.2), shaded once:
// no overdraw of glass behind glass and no helper lanes tracing rays. Pixels without one clear
// the layer, which the forward pass then blends over. The guide feeds translucent_denoise.slang.
// A non-finite sample counts as untraced, like the half-rate pixels. Layer 0 of the dispatch
// follows the reflecting chains and layer 1 the refracting ones: one thread for both would trace
// them one after the other, and the pass ends with its longest thread.
void resolveTranslucent(uint2 pixel, uint share, bool reconstructed, bool ultra)
{
    FrameConstants* frame = gResolve.frame;
    if (any(pixel >= frame.extent))
    {
        return;
    }
    bool refracts = share == kShareRefraction;
    uint target = refracts ? gResolve.translucent : gResolve.reflection;
    float picked = 1.0;
    if (reconstructed && !refracts)
    {
        uint2 cell = pixel;
        for (uint i = 0; i < gResolve.block * gResolve.block; ++i)
        {
            gStorageTextures[target][cell * gResolve.block + uint2(i % gResolve.block, i / gResolve.block)] =
                float4(0.0);
        }
        if (!pickGlass(cell, pixel, picked))
        {
            return;
        }
    }
    uint2 vis = gStorageTexturesUint[gResolve.visibility][pixel].xy;
    if (vis.x == kInvalidInstance)
    {
        gStorageTextures[target][pixel] = float4(0.0);
        if (refracts)
        {
            if (!reconstructed)
            {
                gStorageTextures[gResolve.anchor][pixel] = float4(0.0);
            }
            if (gResolve.whole != nullptr)
            {
                gStorageTextures[gResolve.through][pixel] = float4(0.0);
                gStorageTextures[gResolve.place][pixel] = float4(-1.0);
            }
        }
        return;
    }
    Surface surface = visBufferSurface(frame, vis, pixel);
    PathVertex x = primaryVertex(frame, surface);
    float roughness = baseRoughness(x.lobes);
    // Rough glass shows its own surface: the anchor is x, which the surface motion tracks.
    float4 selfAnchor = refractionAnchor(frame, vis.x, x.position, true);
    float3 radiance = float3(0.0);
    float pathRoughness = roughness;
    float4 anchor = selfAnchor;
    bool moving = false;
    float3 through = float3(0.0);
    float2 place = float2(-1.0);
    float3 shown = float3(1.0);
    // Rough glass traces half its pixels per frame, on an alternating checkerboard; the
    // translucent denoiser fills the others (alpha 0 marks them).
    bool traced = reconstructed || roughness < kHalfRateRoughness ||
                  ((pixel.x + pixel.y + frame.frameIndex) & 1u) == 0;
    if (traced)
    {
        Random random = Random(pixel, frame.frameIndex, kRandomTranslucentResolve + share);
        float3 reflection;
        // The frame of the lighting grid has its pixels as far apart as the whole one has blocks.
        float narrower = gResolve.whole != nullptr ? float(frame.extent.x) / float(gResolve.whole.extent.x) : 1.0;
        float highlightAlpha = min(sqrt(surface.normalTurn / kPi) * narrower, kMaxHighlightAlpha);
        // Whole groups of threads take turns, as a group is as slow as its longest path; and those turns change with
        // each round of the lighting grid's picks, or some pixels would never see one.
        uint turn = (pixel.x >> 3) + (pixel.y >> 3) + frame.frameIndex + frame.frameIndex / 16;
        OpaqueImage image = { gResolve.whole, gResolve.opaque };
        radiance = translucentRadiance(frame, image, gResolve.seen, gResolve.tiles, x, highlightAlpha, turn, share,
                                       reconstructed, ultra, random, reflection, pathRoughness, anchor, moving,
                                       through, place, shown);
        traced = all(isfinite(radiance));
    }
    if (refracts)
    {
        gStorageTextures[gResolve.guide][pixel] = float4(x.material.normal, pathRoughness);
        if (!reconstructed)
        {
            gStorageTextures[gResolve.anchor][pixel] = x.lobes.deltaDielectric ? anchor : selfAnchor;
        }
        if (reconstructed)
        {
            bool shows = any(through > 0.0);
            float reflected = luminance(baseSpecularAlbedo(x.lobes, saturate(dot(x.material.normal, x.v))));
            gStorageTextures[gResolve.through][pixel] =
                float4(shows ? through : x.lobes.deltaDielectric ? shown : x.material.baseColor, reflected);
            gStorageTextures[gResolve.place][pixel] = float4(shows ? place : float2(-1.0), x.distance,
                                                                pathRoughness < kMirrorRoughness ? 1.0 : 0.0);
        }
        else if (gResolve.whole != nullptr)
        {
            gStorageTextures[gResolve.through][pixel] = float4(through, traced ? 1.0 : 0.0);
            gStorageTextures[gResolve.place][pixel] = float4(place, 0.0, 0.0);
        }
    }
    else
    {
        writeTextureFeedback(frame, gResolve.feedback, surface, pixel);
    }
    // The targets are Rgba16Float: a rare bright sample above their range would store +inf.
    float3 stored = min(max(radiance, float3(0.0)) * (picked * frame.exposure), float3(6e4));
    gStorageTextures[target][pixel] = traced ? float4(stored, moving ? kMovingAlpha : 1.0) : float4(0.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void translucentResolveMain(uint3 id : SV_DispatchThreadID)
{
    uint flags = gResolve.frame.flags;
    resolveTranslucent(id.xy, id.z, (flags & kFrameReconstructed) != 0, (flags & kFrameUltraTransmission) != 0);
}

// For a network, without Ultra transmission: a kernel for each half, as what the paths of every pixel do not need
// costs them registers. This one follows them through the glass.
[shader("compute")]
[numthreads(8, 8, 1)]
void networkGlassMain(uint3 id : SV_DispatchThreadID)
{
    resolveTranslucent(id.xy, kShareRefraction, true, false);
}

// This one traces the reflections, for one pixel of each block.
[shader("compute")]
[numthreads(8, 8, 1)]
void networkReflectionMain(uint3 id : SV_DispatchThreadID)
{
    resolveTranslucent(id.xy, kShareReflection, true, false);
}
