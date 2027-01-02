// SPDX-License-Identifier: Apache-2.0
// The two candidate strategies of docs/rendering.md §4.1 and §4.2: light sampling, split
// into receiver-independent tile presampling and a per-receiver finish, and one BSDF-sampled ray.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/atmosphere.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/octahedral.slang";
import "common/random.slang";
import "common/light_samples.slang";
import "common/sampling.slang";
import "common/trace.slang";

// A uniformly distributed point on the selected emissive triangle, with its area pdf (selection
// included). Area sampling needs no receiver, so the whole sample is presampled once per tile.
DiSample presampleTriangle(FrameConstants* frame, SelectedEmitter picked, float2 u, out float pdf)
{
    pdf = 0.0;
    EmitterTriangle t = loadEmitterTriangle(frame, picked.triangle.instance, picked.triangle.primitive);
    float3 edges = cross(t.p1 - t.p0, t.p2 - t.p0);
    float twiceArea = length(edges);
    if (!(twiceArea > 0.0))
    {
        return noSample();
    }
    float3 n = edges / twiceArea;
    float su = sqrt(u.x);
    float3 w = float3(1.0 - su, u.y * su, su * (1.0 - u.y));
    // Seen from the front side, so that surfaceEmission returns the front emission.
    Surface surface = interpolateSurface(frame, t.instance, t.indices, w, -n);
    float3 emitted = surfaceEmission(frame, surface, evaluateMaterial(frame, surface, 0.0));
    if (all(emitted <= 0.0))
    {
        return noSample();
    }
    DiSample s;
    s.light = picked.id;
    s.point = t.p0 * w.x + t.p1 * w.y + t.p2 * w.z;
    s.normal = packEmitterNormal(frame, t.instance, n);
    s.radiance = emitted;
    pdf = picked.selection * 2.0 / twiceArea;
    return s;
}

// One light-sampling candidate for a tile: a finite emitter plus, for triangles, the whole
// sample; lights[] keep only their index and its probability, and are sampled at the receiver (§4.1 strategies).
DiTileSample presampleLight(FrameConstants* frame, float3 u)
{
    DiTileSample t;
    t.sample = noSample();
    t.pdf = 0.0;
    if (frame.finiteProbability <= 0.0)
    {
        return t;
    }
    SelectedEmitter picked = selectFiniteEmitter(frame, 1.0, u.x);
    if (picked.id >= frame.lightCount)
    {
        t.sample = presampleTriangle(frame, picked, u.yz, t.pdf);
        return t;
    }
    t.sample.light = picked.id;
    t.pdf = frame.emitters[picked.id].pdf;
    return t;
}

// Finishes a tile candidate at `x`: `pdf` is the light-sampling pdf in the sample's measure, as
// lightSamplePdf. A light may turn out to shine elsewhere: evaluating the sample finds that.
DiSample finishLightCandidate(FrameConstants* frame, DiTileSample t, float3 x, float2 u, out float pdf)
{
    pdf = t.pdf;
    DiSample s = t.sample;
    if (s.light == kDiLightNone || s.light >= frame.lightCount)
    {
        return s;
    }
    LightRecord light = frame.lights[s.light];
    if (light.type == kLightRect)
    {
        float2 r = u * 2.0 - 1.0;
        s.point = light.position + light.tangent * r.x + light.bitangent * r.y;
        pdf /= rectArea(light);
        return s;
    }
    s.point = light.position;
    if (light.radius <= 0.0)
    {
        return s; // Punctual: discrete.
    }
    // Uniform direction in the cone that the sphere subtends.
    float3 toLight = light.position - x;
    float d2 = dot(toLight, toLight);
    float radius2 = light.radius * light.radius;
    if (d2 <= max(radius2, 1e-12))
    {
        pdf = 0.0;
        return s;
    }
    float distance = sqrt(d2);
    float cap = sphereCapHeight(light.radius, distance);
    float cosTheta = 1.0 - u.x * cap;
    float along = distance * cosTheta;
    float near = max(along - sqrt(max(radius2 - (d2 - along * along), 0.0)), 0.0);
    s.point = x + coneDirection(toLight / distance, cosTheta, 2.0 * kPi * u.y) * near;
    pdf = toSampleMeasure(frame, s, x, pdf / (2.0 * kPi * cap));
    return s;
}

// The BSDF candidate: one BSDF-sampled ray from `r`, and the emitter it reaches first. The ray
// itself is the candidate's opaque visibility test. Like a shadow ray (§9.5) it passes blended and
// transmissive surfaces, so the light candidates' mixture pdf holds behind glass too; the final
// shadow ray applies their transmittance.
DiSample traceBsdfCandidate(FrameConstants* frame, DiReceiver r, float3 u, out float pdf)
{
    pdf = 0.0;
    BsdfSample bs = sampleBsdf(frame.bsdfLuts, r.material, r.v, u, false);
    bool behind = dot(bs.direction, r.geometric) <= 0.0;
    if (bs.pdf <= 0.0 || bs.transmitted || (behind && !bs.diffuseTransmitted))
    {
        return noSample();
    }
    float3 d = bs.direction;
    RayDesc ray;
    ray.Origin = receiverOrigin(r, d);
    ray.Direction = d;
    ray.TMin = 0.0;
    ray.TMax = 1e30;
    TraceHit closest;
    bool hit = traceClosest(frame, ray, kTlasMaskOpaque, 0.0, closest);
    float geometry = hit ? closest.distance : 1e30;

    // Analytic emitters: a light's own proxy surface coincides with it, so allow 1 % slack.
    DiSample s = noSample();
    float nearest = geometry * 1.01 + 1e-3;
    for (uint j = 0; j < frame.rayLightCount; ++j)
    {
        uint i = frame.rayLights[j];
        LightHit lh;
        if (frame.lights[i].type != kLightDirectional && intersectLight(frame.lights[i], r.position, d, lh) && lh.distance <= nearest)
        {
            nearest = lh.distance;
            s.light = i;
            s.point = r.position + d * lh.distance;
        }
    }
    if (s.light == kDiLightNone)
    {
        if (!hit)
        {
            return noSample();
        }
        uint instance = closest.instance;
        if (!isEmitterInstance(frame, instance) || (frame.instances[instance].flags & kInstanceLightProxy) != 0)
        {
            return noSample();
        }
        Surface light = hitSurface(frame, instance, closest.primitive, closest.barycentrics, d);
        float3 emitted = surfaceEmission(frame, light, evaluateMaterial(frame, light, 0.0));
        if (all(emitted <= 0.0))
        {
            return noSample();
        }
        s.light = frame.lightCount + frame.instances[instance].emitter + closest.primitive;
        s.point = light.position;
        s.normal =
            packEmitterNormal(frame, instance, light.frontFace ? light.geometricNormal : -light.geometricNormal);
        s.radiance = emitted;
    }
    pdf = bsdfSamplePdf(frame, s, r, d);
    return s;
}

// The random numbers of draw `j` within a light, from those of its candidate: a shifted lattice.
float2 drawOffset<let kDraws : uint>(float2 u, uint j)
{
    return frac(u + float2(float(j) / float(kDraws), 0.5 * float(j & 1)));
}

// The light of a tile's sample `s` at `r` without the BSDF, to choose between draws by: positive wherever
// incidentLight and the surface have some. Up to a factor for a triangle, whose stored normal is not normalized.
float lightProxy(FrameConstants* frame, DiSample s, DiReceiver r)
{
    float3 toLight = s.point - r.position;
    float d2 = max(dot(toLight, toLight), 1e-12);
    float emitted;
    if (s.light >= frame.lightCount)
    {
        emitted = -dot(octahedralAxis(s.normal), toLight);
        emitted = luminance(s.radiance) * ((s.normal & 1u) != 0 ? abs(emitted) : max(emitted, 0.0));
    }
    else if (frame.lights[s.light].type == kLightRect)
    {
        LightRecord light = frame.lights[s.light];
        emitted = luminance(light.color) * light.intensity * max(-dot(light.direction, toLight), 0.0);
    }
    else
    {
        IncidentLight l = incidentLight(frame, s, r.position);
        return luminance(l.radiance) * max(dot(l.direction, r.material.normal), kDiProxyMinCosine);
    }
    return emitted * max(dot(r.material.normal, toLight), kDiProxyMinCosine * sqrt(d2)) / (d2 * d2);
}

// One light candidate at `r` from light tile `tile` of `tiles`, streamed into `stream`. Tile entries are independent draws of
// the light-sampling distribution, so a uniform pick among them is a light-sampling candidate. `lightCount` and
// `bsdfCount`: of all candidates of the pixel, for their MIS weights.
void addLightCandidate<let kDraws : uint>(FrameConstants* frame, DiTileSample* tiles, DiReceiver r, uint tile,
                                          float lightCount, float bsdfCount, inout DiStream stream, inout Random random)
{
    // Resampling within resampling (Talbot 2005): the chosen entry stands for its draws with the weight
    // sum / proxy, whatever the proxy is, as long as it is positive wherever the target is. The draws are
    // neighbors in the tile, whose entries are independent: one read of the cache and one random entry
    // serve them all.
    const uint kGroups = kDiTileSize / kDraws;
    DiTileSample* entries =
        &tiles[tile * kDiTileSize + min(uint(random.next() * float(kGroups)), kGroups - 1) * kDraws];
    float2 u = random.next2();
    float v = random.next(); // Uniform again after each choice, for the next one.
    DiSample chosen = noSample();
    float chosenPdf = 0.0;
    float chosenProxy = 0.0;
    float sum = 0.0;
    for (uint j = 0; j < kDraws; ++j)
    {
        float pdf;
        DiSample s = finishLightCandidate(frame, entries[j], r.position, drawOffset<kDraws>(u, j), pdf);
        if (!(pdf > 0.0))
        {
            continue;
        }
        float proxy = lightProxy(frame, s, r);
        float weight = proxy / pdf;
        if (!(weight > 0.0))
        {
            continue; // Before any light it would use up `v`.
        }
        sum += weight;
        v *= sum;
        if (v < weight)
        {
            v /= weight;
            chosen = s;
            chosenPdf = pdf;
            chosenProxy = proxy;
        }
        else
        {
            v = (v - weight) / max(sum - weight, 1e-30);
        }
    }
    if (!(chosenProxy > 0.0))
    {
        return;
    }
    IncidentLight light = incidentLight(frame, chosen, r.position);
    float target = luminance(evaluateIncident(frame, chosen, light, r).value);
    float bsdfPdf = bsdfCount > 0.0 ? bsdfSamplePdf(frame, chosen, r, light.direction) : 0.0;
    float mixture = lightCount + bsdfCount * bsdfPdf / chosenPdf;
    stream.add(chosen, target * sum / (chosenProxy * mixture), target, random.next());
}
