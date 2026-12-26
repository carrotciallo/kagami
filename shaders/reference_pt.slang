// SPDX-License-Identifier: Apache-2.0
// Reference path tracer (docs/rendering.md §3.3): the Converge-mode ground truth the real-time
// path is gated against. One inline-RayQuery megakernel path per pixel and frame:
// - a jittered primary ray through the TLAS, up to kMaxBounces scattering vertices (plus
//   kMaxInterfaceEvents at dielectric interfaces), Russian roulette from vertex kRouletteBounce on;
// - one NEE sample per vertex through the §4.1 light selection (common/emitters.slang, shared
//   with the real-time path), MIS-weighted against BSDF-sampled hits of the finite-solid-angle
//   emitters (rect and sphere lights, directional disks, emissive triangles, the atmosphere's
//   sky above the horizon) with the power heuristic; delta lights take weight 1;
// - the shared BSDF (common/bsdf.slang), including rough dielectric interfaces with Beer-Lambert
//   absorption inside volumes; thin-walled surfaces (thickness 0) transmit without bending;
// - alpha-blended surfaces pass with probability 1 - alpha (stochastic transparency), cut-out
//   texels always; neither casts shadows below its cutoff, and blended surfaces cast none;
// - caustics rule (§9.5): shadow rays from opaque vertices treat transmissive occluders as
//   straight-line attenuators (transmission, 1 - F, Beer-Lambert) with NEE weight 1, so after an
//   opaque vertex the path adds no light through refraction, from NEE or from BSDF hits, and
//   that includes emissive triangles. On a dielectric interface NEE also samples the rough
//   refraction lobe (a light behind the surface), MIS-weighted like reflection, and its shadow
//   rays stop at transmissive surfaces: light through further glass is the BSDF path's, never
//   both. Mirror-smooth interfaces (below kMirrorRoughness) are exact deltas that NEE cannot
//   sample, and their reflection after an opaque vertex is a caustic too (L S D E). Thin-walled
//   transmission undoes the bend, so NEE leaves it to BSDF hits (weight 1).
//   The ground below the atmosphere's horizon has no NEE, so BSDF samples always collect it; so
//   do emissive surfaces NEE leaves out (blended, cut-out, transmissive). The camera sees
//   directional disks (suns) directly.
// - the uniform environment (no atmosphere) takes one cosine-sampled shadow ray per opaque vertex
//   about the shading normal, MIS-weighted against BSDF misses; glass blocks it, so light through
//   glass stays the BSDF path's. It is indirect light: it runs with indirect lighting, as the
//   misses did, whatever the direct-lighting flag (#216: at 2 spp, dense geometry left most
//   opaque vertices with no sky sample at all).
// Light proxies (kInstanceLightProxy) show their emission to the camera only; deeper vertices
// see the analytic rect instead.
// Fog (FrameConstants fog*): an exponential-height medium with grey extinction outside dielectric
// volumes. Free-flight distances are sampled analytically, so a path that passes a segment keeps
// its throughput and one that scatters takes the albedo; scattering vertices count as opaque
// bounces, with NEE and Henyey-Greenstein phase sampling MIS-weighted like a BSDF. Shadow rays
// take the fog's transmittance in closed form.
// Excluded: radiance cache, denoiser, TAAU, particles.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/environment.slang";
import "common/bsdf.slang";
import "common/emitters.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/mirror_lights.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/subsurface.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<ReferenceParams> gParams;

// Scattering vertices on non-transmissive surfaces. Dielectric interface events (refraction and
// internal reflection) have their own budget: rough glass traps paths by total internal
// reflection, and truncating them at 8 would cost the rough-glass furnace several percent. The
// 64-vertex bounds are loop safety caps only: Russian roulette from vertex 3 terminates paths far
// earlier, while an 8-vertex cap truncated high-albedo enclosed rooms by ~15% (#58).
static const uint kMaxBounces = 64;
static const uint kMaxInterfaceEvents = 64;
static const uint kRouletteBounce = 3;
// Surfaces a single ray segment may pass through (stochastic transparency, cutouts, glass for
// shadow rays) before it is treated as blocked.
static const uint kMaxPassThrough = 16;

struct PathHit
{
    float distance;
    Surface surface;
    MaterialSample material;
    float transmission; // Weight of the dielectric interface: transmission * (1 - metallic).
    uint instance;
    uint primitive;
};

// Closest triangle along the segment, with its surface and material. False on a miss.
bool traceHit(FrameConstants* frame, float3 origin, float3 direction, float maxDistance, float traveled,
              out PathHit hit)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = maxDistance;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
    query.TraceRayInline(gAccelerationStructures[NonUniformResourceIndex(frame.tlas)], RAY_FLAG_NONE, 0xFF, ray);
    while (query.Proceed())
    {
    }
    if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
    {
        hit = (PathHit)0;
        return false;
    }
    uint instance = query.CommittedInstanceID();
    float2 b = query.CommittedTriangleBarycentrics();
    InstanceRecord record = frame.instances[instance];
    MeshRecord mesh = frame.meshes[record.mesh];
    hit.instance = instance;
    hit.primitive = query.CommittedPrimitiveIndex();
    uint3 indices = primitiveIndices(mesh, record.blasLod, hit.primitive);
    hit.distance = traveled + query.CommittedRayT();
    hit.surface = interpolateSurface(frame, instance, indices, float3(1.0 - b.x - b.y, b.x, b.y), direction);
    hit.material = evaluateMaterial(frame, hit.surface, 0.0);
    hit.transmission = hit.material.transmission * (1.0 - hit.material.metallic);
    return true;
}

// Closest surface the path scatters at, skipping cut-out texels and, with probability 1 - alpha,
// alpha-blended surfaces. False on a miss.
bool tracePath(FrameConstants* frame, float3 origin, float3 direction, inout Random random, out PathHit hit)
{
    float traveled = 0.0;
    for (uint i = 0; i < kMaxPassThrough; ++i)
    {
        if (!traceHit(frame, origin, direction, 1e30, traveled, hit))
        {
            return false;
        }
        MaterialRecord record = frame.materials[hit.surface.material];
        uint alphaMode = record.flags & kMaterialAlphaModeMask;
        bool skip = (alphaMode == kAlphaModeMask && hit.material.alpha < alphaCutoff(record)) ||
                    (alphaMode == kAlphaModeBlend && random.next() >= hit.material.alpha);
        if (!skip)
        {
            return true;
        }
        traveled = hit.distance;
        origin = leaveSurface(hit.surface, -hit.surface.geometricNormal);
    }
    return false;
}

struct Visibility
{
    float3 transmittance;
    bool throughTransmissive;
};

// Straight-line visibility of a light sample (§9.5): blended surfaces and cut-out texels pass,
// transmissive surfaces attenuate (or, with `glassBlocks`, block), anything else blocks.
Visibility shadowSegment(FrameConstants* frame, float3 origin, float3 direction, float distance, bool glassBlocks)
{
    Visibility r;
    r.transmittance = float3(1.0);
    r.throughTransmissive = false;
    float remaining = distance;
    for (uint i = 0; i < kMaxPassThrough; ++i)
    {
        PathHit hit;
        if (!traceHit(frame, origin, direction, remaining, 0.0, hit))
        {
            r.transmittance *= fogTransmittance(frame, origin, direction, remaining);
            return r;
        }
        MaterialRecord record = frame.materials[hit.surface.material];
        uint alphaMode = record.flags & kMaterialAlphaModeMask;
        bool passes = alphaMode == kAlphaModeBlend ||
                      (alphaMode == kAlphaModeMask && hit.material.alpha < alphaCutoff(record));
        if (!passes)
        {
            if (hit.transmission <= 0.0 || glassBlocks)
            {
                r.transmittance = float3(0.0);
                return r;
            }
            MaterialSample m = hit.material;
            bool exiting = !hit.surface.frontFace && m.thickness > 0.0;
            float eta = exiting ? 1.0 / m.ior : m.ior;
            float fresnel = fresnelDielectric(abs(dot(direction, m.normal)), eta);
            r.transmittance *= m.baseColor * (hit.transmission * (1.0 - fresnel));
            // The segment up to here ran inside the volume or through the fog.
            r.transmittance *= exiting ? volumeTransmittance(m, hit.distance)
                                       : float3(fogTransmittance(frame, origin, direction, hit.distance));
            r.throughTransmissive = true;
            if (all(r.transmittance <= 0.0))
            {
                return r;
            }
        }
        else
        {
            r.transmittance *= fogTransmittance(frame, origin, direction, hit.distance);
        }
        remaining -= hit.distance;
        origin = leaveSurface(hit.surface, -hit.surface.geometricNormal);
    }
    r.transmittance = float3(0.0);
    return r;
}

// shadowSegment over the whole way to a light, which leads over the mirrors of `mirrorLight` after `distance`
// (common/mirror_lights.slang).
Visibility shadowRay(FrameConstants* frame, float3 origin, float3 direction, float distance, bool glassBlocks,
                     uint mirrorLight = kNoMirrorLight)
{
    Visibility r = shadowSegment(frame, origin, direction, distance, glassBlocks);
    for (uint i = mirrorLight == kNoMirrorLight ? 0 : frame.mirrorLights[mirrorLight].mirrorCount;
         i > 0 && any(r.transmittance > 0.0); --i)
    {
        distance = followMirrorLight(frame, frame.mirrorLights[mirrorLight], i - 1, origin, direction);
        Visibility next = shadowSegment(frame, origin, direction, distance, glassBlocks);
        r.transmittance *= next.transmittance;
        r.throughTransmissive = r.throughTransmissive || next.throughTransmissive;
    }
    return r;
}

float maxComponent(float3 c)
{
    return max(c.x, max(c.y, c.z));
}

// Russian roulette from vertex kRouletteBounce on; false ends the path.
bool survives(uint vertex, inout Random random, inout float3 throughput)
{
    if (vertex < kRouletteBounce)
    {
        return true;
    }
    float survive = saturate(maxComponent(throughput));
    if (random.next() >= survive)
    {
        return false;
    }
    throughput /= survive;
    return true;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void referenceMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    bool lightsOn = (frame.flags & kFrameDirectLighting) != 0;
    bool indirectOn = (frame.flags & kFrameIndirectLighting) != 0;
    Random random = Random(id.xy, frame.frameIndex, kRandomReference);
    float2 pixel = float2(id.xy) + random.next2();
    float3 origin = cameraRayOrigin(frame, pixel);
    float3 direction = cameraRay(frame, pixel);
    float3 throughput = float3(1.0);
    float3 radiance = float3(0.0);
    float previousPdf = 0.0;          // BSDF pdf of `direction`, for MIS of emitter hits.
    float3 previousPosition = float3(0.0); // The vertex `direction` leaves, where NEE sampled.
    bool previousUnsampled = false;   // NEE cannot produce `direction` (delta, thin-walled): weight 1.
    float previousNeePdf = 0.0;       // Environment NEE pdf of the sampled `direction`; 0 if none ran.
    bool scatteredOpaque = false;     // The path has scattered at a non-transmissive surface.
    bool causticSegment = false;      // Refracted or delta-reflected since that opaque vertex: lights are NEE's.
    bool sampledLights = false;       // An opaque vertex took NEE.
    bool mirrorSegment = false;       // Only flat mirrors since then: its NEE has their directional light (§4.7).
    uint channel = kAllChannels;      // The one channel a dispersed path carries (§9.2).

    uint bounces = 0;    // Vertices on non-transmissive surfaces.
    uint interfaces = 0; // Vertices on dielectric interfaces.
    for (uint vertex = 0; vertex < kMaxBounces + kMaxInterfaceEvents; ++vertex)
    {
        PathHit hit;
        bool found = tracePath(frame, origin, direction, random, hit);
        // Free flight through the fog; a segment that ends on a volume's back face ran inside it.
        bool inVolume = found && hit.transmission > 0.0 && hit.material.thickness > 0.0 && !hit.surface.frontFace;
        FogEvent fog = { kNoScatter, float3(0.0), 0.0 };
        if (fogActive(frame) && !inVolume)
        {
            fog = sampleFogEvent(frame, origin, direction, random);
        }
        bool scatters = fog.distance < (found ? hit.distance : 1e30);
        if (lightsOn && vertex > 0 && !causticSegment)
        {
            for (uint j = 0; j < frame.rayLightCount; ++j)
            {
                uint i = frame.rayLights[j];
                LightHit lh;
                if (!(mirrorSegment && i < frame.directionalCount) &&
                    intersectLight(frame.lights[i], origin, direction, lh) &&
                    (!found || lh.distance <= hit.distance * 1.001 + 1e-4) && (!scatters || lh.distance <= fog.distance))
                {
                    float w = previousUnsampled
                                  ? 1.0
                                  : powerHeuristic(previousPdf,
                                                   lightSelectionPdf(frame, frameMix(frame), origin, i) * lh.pdf);
                    radiance += throughput * lh.radiance * w;
                }
            }
        }
        if (scatters)
        {
            // A fog scattering vertex: the albedo, then NEE and the phase function in place of
            // the BSDF. It is an opaque vertex for the caustics rule.
            float3 p = origin + direction * fog.distance;
            throughput *= fog.albedo;
            ++bounces;
            scatteredOpaque = true;
            causticSegment = false;
            sampledLights = true;
            mirrorSegment = false;
            bool continues = indirectOn && bounces < kMaxBounces && interfaces < kMaxInterfaceEvents;
            if (lightsOn)
            {
                uint kind;
                LightSample ls = sampleEmitters(frame, p, float3(random.next(), random.next2()), kind);
                if (ls.valid)
                {
                    float phase = hgPhase(fog.g, dot(direction, ls.direction));
                    Visibility vis = shadowRay(frame, p, ls.direction, ls.distance, false, ls.mirrorLight);
                    float w = ls.pdf > 0.0 && continues && !vis.throughTransmissive ? powerHeuristic(ls.pdf, phase)
                                                                                     : 1.0;
                    radiance += throughput * ls.value * vis.transmittance * (phase * w);
                }
            }
            if (!continues || !survives(vertex, random, throughput))
            {
                break;
            }
            float3 next = sampleHg(fog.g, direction, random.next2());
            previousPdf = hgPhase(fog.g, dot(direction, next));
            previousPosition = p;
            previousUnsampled = false;
            previousNeePdf = 0.0;
            origin = p;
            direction = next;
            continue;
        }
        if (!found)
        {
            float3 environment = environmentRadiance(frame, direction);
            float skyPdf = lightsOn ? skyHitPdf(frame, frame.skyProbability, direction) : 0.0;
            if (vertex == 0)
            {
                environment += directionalDisks(frame, direction);
            }
            else if (skyPdf > 0.0)
            {
                // NEE samples the sky too: MIS, and nothing through a caustic segment.
                float w = previousUnsampled ? 1.0 : powerHeuristic(previousPdf, skyPdf);
                environment *= causticSegment ? 0.0 : w;
            }
            else if (!previousUnsampled && previousNeePdf > 0.0)
            {
                environment *= powerHeuristic(previousPdf, previousNeePdf);
            }
            radiance += throughput * environment;
            break;
        }

        Surface s = hit.surface;
        MaterialSample m = hit.material;
        if (hit.transmission > 0.0 && m.dispersion > 0.0)
        {
            // Dispersion: from its first dispersive interface on, the path carries one channel,
            // picked uniformly and weighted by 3, and refracts with that channel's IOR.
            if (channel == kAllChannels)
            {
                channel = min(uint(random.next() * 3.0), 2u);
                float3 only = float3(0.0);
                only[channel] = 3.0;
                throughput *= only;
            }
            m.ior = channelIor(m, channel);
        }
        bool volume = hit.transmission > 0.0 && m.thickness > 0.0;
        bool inside = volume && !s.frontFace;
        if (inside)
        {
            throughput *= volumeTransmittance(m, hit.distance);
        }
        if (vertex > 0 && lightsOn && isEmitterInstance(frame, hit.instance))
        {
            // NEE samples this triangle too: MIS, and nothing through a caustic segment.
            if (!causticSegment)
            {
                float w = previousUnsampled
                              ? 1.0
                              : powerHeuristic(previousPdf, emissiveHitPdf(frame, frame.finiteProbability, hit.instance,
                                                                           hit.primitive, previousPosition,
                                                                           s.position));
                radiance += throughput * surfaceEmission(frame, s, m) * w;
            }
        }
        else if ((s.flags & kInstanceLightProxy) == 0 || vertex == 0)
        {
            radiance += throughput * m.emission;
        }

        float3 v = -direction;
        if (dot(m.normal, v) <= kBsdfMinCos)
        {
            // Interpolated normals turn away from grazing viewers at silhouettes; the BSDF would
            // return nothing there, so shade with the facet instead.
            m.normal = s.geometricNormal;
        }
        bool opaqueVertex = hit.transmission <= 0.0;
        if (opaqueVertex)
        {
            ++bounces;
            scatteredOpaque = true;
            causticSegment = false;
            mirrorSegment = sampledLights && isMirrorSide(frame, hit.instance, s.geometricNormal);
            sampledLights = sampledLights || !isMirrorSide(frame, hit.instance, s.geometricNormal);
        }
        else
        {
            ++interfaces;
        }
        bool continues = indirectOn && bounces < kMaxBounces && interfaces < kMaxInterfaceEvents;
        // §14: SSS replaces the diffuse lobe, picked with its share of the lobe mixture. The
        // surface BSDF below keeps the other lobes and their pdfs scale by the rest.
        float subsurfaceProbability = 0.0;
        float3 subsurfaceAlbedo = float3(0.0);
        if (opaqueVertex && any(m.subsurfaceRadius > 0.0))
        {
            BsdfLobes full = decompose(frame.bsdfLuts, m, v, false);
            subsurfaceProbability = full.probDiffuse;
            subsurfaceAlbedo = full.diffuse * (full.coatAttenuation * full.sheenView);
            m.diffuseLobeOff = true;
        }
        float surfaceProbability = 1.0 - subsurfaceProbability;
        // No NEE through a caustic segment: its lights belong to the opaque vertex's shadow rays.
        if (lightsOn && !causticSegment)
        {
            uint kind;
            LightSample ls = sampleEmitters(frame, s.position, float3(random.next(), random.next2()), kind);
            ls.valid = ls.valid && !(mirrorSegment && ls.directional);
            // Light from behind the surface reaches a diffuse transmitter (§3.1) and, refracted, a
            // dielectric volume's interface, unless an opaque vertex came first (a caustic).
            bool behind = dot(ls.direction, s.geometricNormal) <= 0.0;
            float3 shadowOrigin = leaveSurface(s, behind ? -s.geometricNormal : s.geometricNormal);
            bool refracts = volume && !scatteredOpaque;
            if (ls.valid && (!behind || m.diffuseTransmission > 0.0 || refracts))
            {
                BsdfValue f = evaluateBsdf(frame.bsdfLuts, m, v, ls.direction, inside);
                float3 contribution = (f.diffuse + f.specular) * ls.value;
                if (any(contribution > 0.0))
                {
                    float4 ray = rayToEnd(shadowOrigin, s.position, ls.direction, ls.distance);
                    Visibility vis = shadowRay(frame, shadowOrigin, ray.xyz, ray.w, !opaqueVertex, ls.mirrorLight);
                    float w = 1.0;
                    if (ls.pdf > 0.0 && continues && !vis.throughTransmissive)
                    {
                        w = powerHeuristic(ls.pdf, surfaceProbability *
                                                       bsdfPdf(frame.bsdfLuts, m, v, ls.direction, inside));
                    }
                    radiance += throughput * contribution * vis.transmittance * w;
                }
            }
        }
        bool environmentNee = indirectOn && opaqueVertex && (frame.flags & kFrameAtmosphere) == 0 &&
                              frame.environmentMap == 0 && any(frame.environment > 0.0);
        if (environmentNee)
        {
            // About the shading normal, like the BSDF's diffuse lobe: for a Lambertian surface both
            // strategies then share one pdf, and each unoccluded sample stays exact. Directions
            // below the facet are mirrored across it, as BSDF reflections are below, and both
            // strategies weigh the unmirrored direction.
            float3 l = sampleCosineHemisphere(m.normal, random.next2());
            float pdf = dot(m.normal, l) / kPi;
            BsdfValue f = evaluateBsdf(frame.bsdfLuts, m, v, l, inside);
            float3 contribution = f.diffuse + f.specular;
            if (pdf > 0.0 && any(contribution > 0.0))
            {
                float3 traced = dot(l, s.geometricNormal) > 0.0
                                    ? l
                                    : normalize(l - 2.0 * dot(l, s.geometricNormal) * s.geometricNormal +
                                                1e-4 * s.geometricNormal);
                Visibility vis = shadowRay(frame, leaveSurface(s, s.geometricNormal), traced, 1e30, true);
                float w = continues ? powerHeuristic(pdf, surfaceProbability * bsdfPdf(frame.bsdfLuts, m, v, l, inside))
                                    : 1.0;
                radiance += throughput * contribution * frame.environment * vis.transmittance * (w / pdf);
            }
        }
        // The SSS branch runs even when the path ends here: its exit NEE is direct light.
        if (subsurfaceProbability > 0.0 && random.next() < subsurfaceProbability)
        {
            SubsurfaceExit exit;
            SubsurfaceFrame f = subsurfaceFrame(s.position, m.normal, m.subsurfaceRadius, m.baseColor, hit.instance);
            if (!sampleSubsurfaceExit(frame, f, random, exit))
            {
                break;
            }
            throughput *= subsurfaceAlbedo * exit.weight / subsurfaceProbability;
            Surface x = exit.surface;
            float3 n = evaluateMaterial(frame, x, 0.0).normal;
            if (dot(n, x.geometricNormal) <= 0.0)
            {
                n = x.geometricNormal;
            }
            if (lightsOn)
            {
                // NEE through the exit's unit-albedo Lambert lobe, MIS against cosine sampling.
                uint kind;
                LightSample ls = sampleEmitters(frame, x.position, float3(random.next(), random.next2()), kind);
                float cosine = dot(n, ls.direction);
                if (ls.valid && cosine > 0.0 && dot(ls.direction, x.geometricNormal) > 0.0)
                {
                    float3 shadowOrigin = leaveSurface(x, x.geometricNormal);
                    float4 ray = rayToEnd(shadowOrigin, x.position, ls.direction, ls.distance);
                    Visibility vis = shadowRay(frame, shadowOrigin, ray.xyz, ray.w, false, ls.mirrorLight);
                    float w = ls.pdf > 0.0 && continues && !vis.throughTransmissive
                                  ? powerHeuristic(ls.pdf, cosine / kPi)
                                  : 1.0;
                    radiance += throughput * ls.value * (cosine / kPi) * vis.transmittance * w;
                }
            }
            if (!continues || !survives(vertex, random, throughput))
            {
                break;
            }
            float3 next = sampleCosineHemisphere(n, random.next2());
            if (dot(next, x.geometricNormal) <= 0.0)
            {
                next = normalize(next - 2.0 * dot(next, x.geometricNormal) * x.geometricNormal +
                                 1e-4 * x.geometricNormal);
            }
            previousPdf = max(dot(n, next), 0.0) / kPi;
            previousPosition = x.position;
            previousUnsampled = false;
            previousNeePdf = 0.0;
            origin = leaveSurface(x, x.geometricNormal);
            direction = next;
            continue;
        }
        if (!continues)
        {
            break;
        }

        BsdfSample bs = sampleBsdf(frame.bsdfLuts, m, v, float3(random.next(), random.next2()), inside);
        previousNeePdf = environmentNee && !bs.transmitted && !bs.diffuseTransmitted
                             ? max(dot(m.normal, bs.direction), 0.0) / kPi
                             : 0.0;
        if (bs.pdf <= 0.0 || all(bs.weight <= 0.0))
        {
            break;
        }
        float3 next = bs.direction;
        if (bs.transmitted && !volume)
        {
            // Thin-walled: leave through the parallel back interface, undoing the bend.
            next = refract(next, m.normal, m.ior);
            if (all(next == 0.0))
            {
                break;
            }
        }
        else if (bs.diffuseTransmitted && dot(next, s.geometricNormal) >= 0.0)
        {
            // The same for diffuse transmission, whose directions belong behind the surface.
            next = normalize(next - 2.0 * dot(next, s.geometricNormal) * s.geometricNormal -
                             1e-4 * s.geometricNormal);
        }
        else if (!bs.transmitted && !bs.diffuseTransmitted && dot(next, s.geometricNormal) <= 0.0)
        {
            // Shading normals send some reflections below the geometric surface; mirror them
            // across it instead of dropping them (as the real-time indirect pass does).
            next = normalize(next - 2.0 * dot(next, s.geometricNormal) * s.geometricNormal +
                             1e-4 * s.geometricNormal);
        }
        throughput *= bs.weight / surfaceProbability;
        // Refraction, or a mirror-smooth interface's exact reflection (L S D E), after an opaque
        // vertex: a caustic (§9.5).
        if ((bs.transmitted || bs.delta) && scatteredOpaque)
        {
            causticSegment = true;
        }
        previousPdf = bs.pdf * surfaceProbability;
        previousPosition = s.position;
        previousUnsampled = bs.delta || (bs.transmitted && !volume);

        if (!survives(vertex, random, throughput))
        {
            break;
        }
        bool leavesBack = bs.transmitted || bs.diffuseTransmitted;
        origin = leaveSurface(s, leavesBack ? -s.geometricNormal : s.geometricNormal);
        direction = next;
    }
    // A non-finite sample would poison the 1/N mean of every later frame.
    if (any(isnan(radiance)) || any(isinf(radiance)))
    {
        radiance = float3(0.0);
    }
    gStorageTextures[gParams.radiance][id.xy] = float4(radiance, 1.0);
}
