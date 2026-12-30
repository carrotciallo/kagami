// SPDX-License-Identifier: Apache-2.0
// Glossy and mirror indirect specular (docs/rendering.md §5.3) on pixels with a lobe below the
// roughness cutoff, base or clearcoat (§3.1): one VNDF-sampled reflection ray of one of them, whose
// hit sends back one NEE sample (kMirrorNeeSamples on mirror lobes) plus vertexIndirect. Where it
// meets a mirror, kMirroredRays - 1 more follow. The first
// hit adds no emission, which ReSTIR DI owns, except on mirror lobes (§4.3): DI leaves them out, so
// the exact reflection collects emitters, sun disks and sky itself, with no MIS. A miss adds the
// sky below kSkyGlossyRoughness, where DI leaves the sky out too (it shares an environment map by MIS),
// and nothing above it. Rougher lobes take their light from the GI sample instead.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";
import "common/emitters.slang";
import "common/environment.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/gbuffer.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/light_shafts.slang";
import "common/lights.slang";
import "common/path.slang";
import "common/radiance_cache.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/indirect.slang";
import "common/sampling.slang";
import "common/seen_light.slang";

[[vk::push_constant]] ConstantBuffer<SpecTraceParams> gParams;

static const float kSpecTextureLod = 0.0;
static const float kFootprintCells = 6.0;
static const float kGlossyFootprintCells = 12.0;
static const uint kMirroredRays = 4; // Glossy rays where the first one meets a mirror
static const uint kMirrorFogTaps = 8; // A single one reads a froxel's own noise
static const uint kMirrorNeeSamples = 8; // 16 gains 0.1 SDR RMSE on gallery_sunset's mirror

// The cache lookup jitter for hit x (vertexIndirect), meters: the reflection's ray cone at x, from
// the pixel cone widened by the receiver's curvature (twice the geometric normal change to the
// neighbouring pixels) and by the sampled lobe, against kFootprintCells cells of x's level
// (kGlossyFootprintCells for a sampled glossy lobe; docs/rendering.md §5.1). A narrower cone
// reads one cell for many pixels and frames: a mirror shows the cells of a sparsely trained region
// as stable blobs (#120), and a convex glossy reflector shows their slowly drifting errors, which
// correlate over several cells, as bright patches (#183).
float lookupJitter(FrameConstants* frame, uint2 pixel, DiReceiver r, PathVertex x, float lobeSpread)
{
    float2 center = float2(pixel) + 0.5;
    float pixelSpread = length(cameraRay(frame, center + float2(1.0, 0.0)) - cameraRay(frame, center));
    float curvature = 0.0;
    for (uint axis = 0; axis < 2; ++axis)
    {
        uint2 neighbour = min(pixel + uint2(axis == 0 ? 1 : 0, axis), frame.extent - 1);
        if (gStorageTextures[gParams.gbuffer.position][neighbour].w > 0.0)
        {
            float3 n = gStorageTextures[gParams.gbuffer.geometric][neighbour].xyz;
            curvature = max(curvature, length(n - r.geometric));
        }
    }
    float t = length(x.position - r.position);
    float width = pixelSizeAt(frame, center, r.position) + (pixelSpread + 2.0 * curvature + lobeSpread) * t;
    float cells = (lobeSpread > 0.0 ? kGlossyFootprintCells : kFootprintCells) * kCacheCellSize *
                  exp2(float(cacheBaseLevel(frame, x.position)));
    return 0.5 * max(cells - width, 0.0);
}

bool showsMirror(BsdfLobes lobes)
{
    return baseRoughness(lobes) < kMirrorRoughness || (lobes.coat > 0.0 && lobes.coatRoughness < kMirrorRoughness);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void specTraceMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    float3 imageMotion = float3(0.0);
    gStorageTextures[gParams.imageMotion][id.xy] = float4(0.0);
    if ((frame.flags & kFrameIndirectLighting) == 0)
    {
        return;
    }
    DiReceiver r = receiverFromGBuffer(frame.bsdfLuts, loadGBuffer(frame, gParams.gbuffer, id.xy));
    if (!r.valid || roughSpecular(frame, r))
    {
        return;
    }
    Random random = Random(id.xy, frame.frameIndex, kRandomSpecTrace);
    // One ray for the smooth lobes, base or clearcoat, picked by their albedos (§3.1).
    BsdfLobes lobes = r.lobes;
    float3 n = r.material.normal;
    float nv = dot(n, r.v);
    float limit = specTraceLimit(frame, lobes);
    bool baseSmooth = baseRoughness(lobes) < limit && nv > kBsdfMinCos;
    bool coatSmooth = lobes.coat > 0.0 && lobes.coatRoughness < limit &&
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
    float lobeRoughness = coat ? lobes.coatRoughness : baseRoughness(lobes);
    bool mirror = lobeRoughness < kMirrorRoughness;
    lobes.baseSpecularOn = coat ? 0.0 : 1.0;
    lobes.coatOn = coat ? 1.0 : 0.0;
    lobes.sheenOn = 0.0;
    float3 origin = offsetRayOrigin(r.position, r.geometric);
    // Where the first glossy ray meets a mirror, kMirroredRays - 1 more follow. Those that meet one
    // too share its place, which leaves the mean as it is: the image a mirror shows of small lamps
    // is found by chance alone.
    float3 sum = float3(0.0);
    float count = 0.0;
    float hitDistance = kMaxHitDistance;
    uint rays = 1;
    [loop]
    for (uint i = 0; i < rays; ++i)
    {
        float3 direction;
        float3 weight;
        float pdf = 0.0;        // Of a sampled glossy lobe.
        float lobeSpread = 0.0; // Radians: its cone.
        if (mirror)
        {
            direction = reflect(-r.v, lobeNormal);
            weight = (coat ? float3(coatAlbedo(lobes)) : baseSpecularAlbedo(lobes, nv)) / chance;
        }
        else
        {
            direction = coat ? sampleCoatDirection(lobes, r.v, random.next2())
                             : reflect(-r.v, sampleBaseNormal(lobes, n, r.v, random.next2()));
            pdf = coat ? coatReflectionPdf(lobes, r.v, direction) : baseReflectionPdf(lobes, n, r.v, direction);
            weight = pdf > 0.0 ? evaluateLobes(lobes, n, r.v, direction).specular / (pdf * chance) : float3(0.0);
            lobeSpread = rsqrt(max(pdf, 1e-6));
        }
        if (dot(direction, r.geometric) <= 0.0 || dot(direction, lobeNormal) <= kBsdfMinCos || all(weight <= 0.0))
        {
            continue;
        }
        PathVertex x;
        bool found = traceVertex(frame, origin, direction, kSpecTextureLod, kRayMaskAll, x);
        x.mirrorSide = x.mirrorSide && !mirror; // DI left the mirror lobe out.
        bool mirrored = found && !mirror && showsMirror(x.lobes);
        if (i > 0 && !mirrored)
        {
            continue;
        }
        if (mirrored && i == 0)
        {
            rays = extraRays(frame, kMirroredRays);
            markSignal(gParams.frame, gParams.signals.marks, id.xy, kSignalMirrored);
        }
        float3 radiance = mirror ? mirrorEmission(frame, origin, direction, found, x, 0.0) : float3(0.0);
        // What a reflection shows behind glass, a window or a bottle; the glass itself sends back next to nothing.
        float3 through = float3(1.0);
        bool shade = found;
        if (found && x.lobes.dielectric > 0.0)
        {
            float3 light;
            shade = followInterfaces(frame, kSpecTextureLod, random, x, light, through, mirror);
            radiance += light;
        }
        float3 known;
        if (shade && seenLight(frame, gParams.seen, x, known))
        {
            radiance += through * known;
        }
        else if (shade)
        {
            // Mirrors skip spatial filtering (§6.1), so the light selection of a single NEE sample
            // (sun, sky or emitter) shows as grain in the reflection; average kMirrorNeeSamples.
            uint samples = mirror ? kMirrorNeeSamples : 1;
            float3 direct = float3(0.0);
            for (uint k = 0; k < samples; ++k)
            {
                direct += vertexDirect(frame, x, random, continuationSpecularShare(x));
            }
            float jitter = lookupJitter(frame, id.xy, r, x, lobeSpread);
            radiance += through * (direct / float(samples) +
                                   vertexIndirect(frame, x, kSpecTextureLod, jitter, random, true));
        }
        else if (!found && !mirror)
        {
            // Lobes below kSkyGlossyRoughness take the sky from this ray; DI leaves it out, but for its
            // share of an environment map (§4.3).
            radiance += lobeRoughness < kSkyGlossyRoughness
                            ? environmentRadiance(frame, direction) * powerHeuristic(pdf, glossySkyPdf(frame, direction))
                            : missRadiance(frame, direction);
        }
        if (i == 0 && found)
        {
            hitDistance = length(x.position - r.position);
            // The mirror shows the hit's displacement reflected (§6.2).
            imageMotion = mirror && !coat ? reflect(x.displacement, lobeNormal) : float3(0.0);
        }
        float distance = found ? length(x.position - origin) : kSkyDistance;
        if (mirror && (frame.flags & kFrameLightShafts) != 0)
        {
            // Mirrors skip spatial filtering, so the shafts come from their maps, as in dn_compose: read from the
            // froxels, they were blobs that crawled over the glass.
            float transmittance = fogTransmittance(frame, origin, direction, distance);
            radiance = radiance * transmittance +
                       softFogAlong(frame, gParams.fogSourceSoft, origin, direction, distance, transmittance, 0.5,
                                    kMirrorFogTaps) +
                       lightShafts(frame, gParams.shafts, origin, direction, distance, kShaftStep, shaftOffset(frame, id.xy));
        }
        else
        {
            radiance = fogAlong(frame, origin, direction, distance, radiance, mirror ? 0.5 : random.next(),
                                mirror ? kMirrorFogTaps : 1);
        }
        float3 value = weight * radiance;
        sum += all(isfinite(value)) ? value : float3(0.0);
        count += 1.0;
    }
    if (count > 0.0)
    {
        addSpecular(gParams.signals, id.xy, sum / count, hitDistance, frame.exposure);
        gStorageTextures[gParams.imageMotion][id.xy] = float4(imageMotion, 0.0);
    }
}
