// SPDX-License-Identifier: Apache-2.0
// The two ReSTIR DI candidate strategies of docs/rendering.md §4.1 and §4.2: light sampling, split
// into receiver-independent tile presampling and a per-receiver finish, and one BSDF-sampled ray.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/atmosphere.slang";
import "common/bsdf.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/restir_di.slang";
import "common/trace.slang";

// §4.1 emitter selection: a lights[] index, an alias-table index (>= lightCount) of an emissive
// triangle, kDiLightSky, or kDiLightNone when nothing can be selected.
SelectedEmitter selectEmitter(FrameConstants* frame, float pick)
{
    SelectedEmitter none;
    none.triangle.instance = 0;
    none.triangle.primitive = 0;
    none.selection = 0.0;
    if (pick < frame.directionalProbability)
    {
        none.id = min(uint(pick / frame.directionalProbability * float(frame.directionalCount)),
                      frame.directionalCount - 1);
        return none;
    }
    pick -= frame.directionalProbability;
    if (pick < frame.skyProbability)
    {
        none.id = kDiLightSky;
        return none;
    }
    pick -= frame.skyProbability;
    if (frame.finiteProbability <= 0.0 || frame.emitterCount == 0)
    {
        none.id = kDiLightNone;
        return none;
    }
    return selectFiniteEmitter(frame, frame.finiteProbability, pick);
}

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

// One light-sampling candidate for a tile: selection plus, for triangles and the sky, the whole
// sample; lights[] keep only their index and are sampled at the receiver (§4.1 strategies).
DiTileSample presampleLight(FrameConstants* frame, float3 u)
{
    DiTileSample t;
    t.sample = noSample();
    t.pdf = 0.0;
    SelectedEmitter picked = selectEmitter(frame, u.x);
    if (picked.id == kDiLightNone)
    {
        return t;
    }
    if (picked.id == kDiLightSky)
    {
        t.sample.light = kDiLightSky;
        t.sample.point = sampleSkyDirection(frame.sky, u.yz);
        t.pdf = lightSamplePdf(frame, t.sample, float3(0.0));
        return t;
    }
    if (picked.id >= frame.lightCount)
    {
        t.sample = presampleTriangle(frame, picked, u.yz, t.pdf);
        return t;
    }
    t.sample.light = picked.id;
    return t;
}

// Finishes a tile candidate at `x`: `pdf` is the light-sampling pdf in the sample's measure.
DiSample finishLightCandidate(FrameConstants* frame, DiTileSample t, float3 x, float2 u, out float pdf)
{
    pdf = t.pdf;
    if (t.sample.light == kDiLightNone || t.sample.light >= frame.lightCount)
    {
        return t.sample;
    }
    pdf = 0.0;
    LightRecord light = frame.lights[t.sample.light];
    LightSample ls = sampleLight(light, x, u);
    if (!ls.valid)
    {
        return noSample();
    }
    DiSample s = noSample();
    s.light = t.sample.light;
    if (light.type == kLightDirectional)
    {
        s.point = ls.direction;
    }
    else if (light.type == kLightSpot && light.radius <= 0.0)
    {
        s.point = light.position;
    }
    else
    {
        // sampleLight stops rect samples short of the proxy; spheres return the exact distance.
        s.point = x + ls.direction * (light.type == kLightRect ? ls.distance / 0.999 : ls.distance);
    }
    pdf = lightSamplePdf(frame, s, x);
    return s;
}

DiSample nearestAnalyticLight<let kCompact : bool>(FrameConstants* frame, float3 origin,
                                                    float3 d, float geometry)
{
    // Analytic emitters: a light's own proxy surface coincides with it, so allow 1 % slack.
    DiSample s = noSample();
    float nearest = geometry * 1.01 + 1e-3;
    for (uint j = 0; j < rayLightCount<kCompact>(frame); ++j)
    {
        uint i = rayLightId<kCompact>(frame, j);
        LightHit lh;
        if (intersectLight(frame.lights[i], origin, d, lh) && lh.distance <= nearest)
        {
            nearest = lh.distance;
            s.light = i;
            s.point = frame.lights[i].type == kLightDirectional ? d : origin + d * lh.distance;
        }
    }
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

    DiSample s;
    if (hasCompactRayLights(frame))
    {
        s = nearestAnalyticLight<true>(frame, r.position, d, geometry);
    }
    else
    {
        s = nearestAnalyticLight<false>(frame, r.position, d, geometry);
    }
    if (s.light == kDiLightNone && hit)
    {
        uint instance = closest.instance;
        if (!isEmitterInstance(frame, instance) || (frame.instances[instance].flags & kInstanceLightProxy) != 0)
        {
            return noSample();
        }
        float2 b = closest.barycentrics;
        uint primitive = closest.primitive;
        InstanceRecord record = frame.instances[instance];
        MeshRecord mesh = frame.meshes[record.mesh];
        Surface hitSurface = interpolateSurface(frame, instance, primitiveIndices(mesh, record.blasLod, primitive),
                                                float3(1.0 - b.x - b.y, b.x, b.y), d);
        float3 emitted = surfaceEmission(frame, hitSurface, evaluateMaterial(frame, hitSurface, 0.0));
        if (all(emitted <= 0.0))
        {
            return noSample();
        }
        s.light = frame.lightCount + frame.instances[instance].emitter + primitive;
        s.point = hitSurface.position;
        s.normal = packEmitterNormal(frame, instance,
                                     hitSurface.frontFace ? hitSurface.geometricNormal : -hitSurface.geometricNormal);
        s.radiance = emitted;
    }
    else if (s.light == kDiLightNone)
    {
        if (frame.skyProbability <= 0.0)
        {
            return noSample();
        }
        s.light = kDiLightSky;
        s.point = d;
    }
    pdf = bsdfSamplePdf(frame, s, r, d);
    return s;
}

