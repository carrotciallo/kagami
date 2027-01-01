// SPDX-License-Identifier: Apache-2.0
// Samples of direct light (docs/rendering.md §4.2): their unshadowed contribution, target function and
// pdfs, the receiver surfaces they are evaluated at, and streaming resampling. The candidate strategies
// are in light_candidates.slang.
//
// Reservoirs hold samples of finite emitters, lamps and emissive triangles, or of the sky. The
// directional lights take samples of their own in direct_light.
//
// A sample is an emitter plus a point on it. Each emitter kind has its own measure: area for
// spheres, rects and emissive triangles; solid angle for directional disks and the sky; a
// discrete point for punctual and delta directional lights. Pdfs and contributions are always
// expressed in the sample's measure.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/environment.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/gbuffer.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/mirror_lights.slang";
import "common/sampling.slang";
import "common/trace.slang";

static const uint kDiLightCandidates = 4;
// Entries of the light tile that each light candidate is resampled from, by their light at the receiver
// without its BSDF, as half of a closed emitter faces away.
static const uint kDiCandidateDraws = 4;
// Diffuse transmission and grazing highlights also take light from below the shading normal.
static const float kDiProxyMinCosine = 0.05;
static const uint kDiSkyCandidates = 4; // Of the sky's own sample (direct_light)
// §12 knob 3: pixels at least this rough take no BSDF candidate; light sampling covers them.
static const float kDiBsdfCandidateMaxRoughness = 0.25;
// Of a metal, which has no diffuse light to hide the noise of its highlights: the light candidates are chosen without
// the BSDF, and seldom are the lamp that it reflects.
static const float kDiBsdfCandidateMaxMetalRoughness = 0.7;
static const uint kDiMetalBsdfCandidates = 2;
static const uint kDiMetalLightCandidates = 16; // They cost no rays.
// --- Packing ---

uint packOctahedral(float3 n)
{
    float2 p = n.xy / (abs(n.x) + abs(n.y) + abs(n.z));
    if (n.z < 0.0)
    {
        p = (1.0 - abs(p.yx)) * select(p >= 0.0, float2(1.0), float2(-1.0));
    }
    uint2 q = uint2(int2(round(clamp(p, -1.0, 1.0) * 32767.0)) & 0xFFFF);
    return q.x | (q.y << 16);
}

// The direction of a packed normal, of length 0.57 to 1.
float3 octahedralAxis(uint packed)
{
    int2 q = int2(int(packed << 16) >> 16, int(packed) >> 16);
    float2 p = float2(q) / 32767.0;
    float3 n = float3(p, 1.0 - abs(p.x) - abs(p.y));
    float t = saturate(-n.z);
    n.xy += select(n.xy >= 0.0, float2(-t), float2(t));
    return n;
}

float3 unpackOctahedral(uint packed)
{
    return normalize(octahedralAxis(packed));
}

// --- Receivers ---

// The surface a sample lights: `v` points to the camera.
struct DiReceiver
{
    bool valid;
    float3 position;
    float3 geometric;
    float lodOffset; // GBufferPixel::lodOffset.
    bool toon;       // GBufferPixel::toon
    float3 v;
    MaterialSample material;
    BsdfLobes lobes; // decompose(material, v), shared by every sample evaluated here.
};

DiReceiver receiverFromGBuffer(float* luts, GBufferPixel g)
{
    DiReceiver r;
    r.valid = g.valid;
    r.position = g.position;
    r.geometric = g.geometricNormal;
    r.lodOffset = g.lodOffset;
    r.toon = g.toon;
    r.v = g.v;
    r.material = g.material;
    r.lobes = decompose(luts, r.material, r.v, false);
    return r;
}

// Whether the subsurface pass brings the diffuse light of `r`, and the other passes leave it out.
bool subsurfaceElsewhere(FrameConstants* frame, DiReceiver r)
{
    return (frame.flags & kFrameSubsurface) != 0 && any(r.material.subsurfaceRadius > 0.0);
}

// Origin of a ray from `r` towards `direction`: off the side of the surface it leaves through. A ray
// into the back hemisphere (diffuse transmission) starts behind the G-buffer pixel instead.
float3 receiverOrigin(DiReceiver r, float3 direction)
{
    if (dot(direction, r.geometric) >= 0.0)
    {
        return offsetRayOrigin(r.position, r.geometric);
    }
    return offsetRayOrigin(gbufferBackPosition(r.position, r.geometric, r.lodOffset), -r.geometric);
}

// Transmittance (common/trace.slang) of the shadow ray from `r` that `direction` and `distance`, seen
// from r.position, describe.
float3 receiverTransmittance(FrameConstants* frame, DiReceiver r, float3 direction, float distance,
                             uint mirrorLight, out uint blocker, out float blockerDistance)
{
    float3 origin = receiverOrigin(r, direction);
    float4 ray = rayToEnd(origin, r.position, direction, distance);
    return shadowTransmittance(frame, origin, ray.xyz, ray.w, mirrorLight, blocker, blockerDistance);
}

float3 receiverTransmittance(FrameConstants* frame, DiReceiver r, float3 direction, float distance,
                             out uint blocker)
{
    float blockerDistance;
    return receiverTransmittance(frame, r, direction, distance, kNoMirrorLight, blocker, blockerDistance);
}

// The lobes DI shades at `r`: every lobe except mirror ones, whose reflections spec_trace traces (§4.3).
BsdfLobes directLobes(DiReceiver r)
{
    return routeSpecular(r.lobes, kMirrorRoughness, 2.0, true);
}

// --- Samples ---

DiSample noSample()
{
    DiSample s;
    s.light = kDiLightNone;
    s.point = float3(0.0);
    s.radiance = float3(0.0);
    s.normal = 0;
    return s;
}

struct DiReservoir
{
    DiSample sample;
    float weight; // Unbiased contribution weight W; 0: empty.
};

DiReservoir emptyReservoir()
{
    DiReservoir r;
    r.sample = noSample();
    r.weight = 0.0;
    return r;
}

// DiSample::normal of an emissive triangle of `instance`: the octahedral front normal `n`, whose
// lowest bit says that the triangle emits from both sides. Evaluating a sample then needs no search
// for its instance (resolveEmitterTriangle).
uint packEmitterNormal(FrameConstants* frame, uint instance, float3 n)
{
    bool doubleSided = (frame.materials[frame.instances[instance].material].flags & kMaterialDoubleSided) != 0;
    return (packOctahedral(n) & ~1u) | (doubleSided ? 1u : 0u);
}

// The pdf with which the kDiSkyCandidates samples of a surface find the direction `d` of an environment
// map, for MIS with the rays of spec_trace. 0 for the other skies, whose reflection in glossy lobes is
// all spec_trace's: they have no small bright spots that its rays would find by chance alone (§4.3).
float glossySkyPdf(FrameConstants* frame, float3 d)
{
    bool sampled =
        (frame.flags & kFrameDirectLighting) != 0 && frame.environmentMap != 0 && frame.skyProbability > 0.0;
    return sampled ? float(kDiSkyCandidates) * environmentMapPdf(frame, d) : 0.0;
}

// The lobes that reflect the light a sky sample brings from `d`, glossy ones with their MIS weight.
BsdfLobes skyLobes(FrameConstants* frame, DiReceiver r, float3 d)
{
    BsdfLobes b = routeSpecular(r.lobes, kSkyGlossyRoughness, 2.0, true);
    float skyPdf = glossySkyPdf(frame, d);
    if (skyPdf <= 0.0)
    {
        return b;
    }
    BsdfLobes glossy = routeSpecular(r.lobes, kMirrorRoughness, kSkyGlossyRoughness, false);
    b.baseSpecularOn +=
        glossy.baseSpecularOn * powerHeuristic(skyPdf, baseReflectionPdf(r.lobes, r.material.normal, r.v, d));
    b.coatOn += glossy.coatOn * powerHeuristic(skyPdf, coatReflectionPdf(r.lobes, r.v, d));
    return b;
}

// Unshadowed reflected radiance of `s` at `r`, in the sample's measure, plus the shadow ray.
struct DiEval
{
    float3 value; // diffuse + specular
    float3 diffuse;
    float3 specular;
    float3 direction;
    float distance;
    // How much area of its emitter a sample may stand for at most (boundedWeight()). No emitter lights a surface more
    // than one that fills the hemisphere (pi, weighted by the cosine), and no surface reflects more than that
    // emitter's own radiance.
    float maxArea;
};

// The light that a sample brings to a position, unshadowed, in the sample's measure.
struct IncidentLight
{
    float3 radiance; // Times the geometry term of the emitter's side.
    float3 direction;
    float distance;
    float geometry; // Solid angle per area of an emitter with one, else 0.
};

IncidentLight incidentLight(FrameConstants* frame, DiSample s, float3 position)
{
    IncidentLight l;
    l.radiance = float3(0.0);
    l.direction = float3(0.0, 0.0, 1.0);
    l.distance = 0.0;
    l.geometry = 0.0;
    if (s.light == kDiLightNone)
    {
        return l;
    }
    if (s.light == kDiLightSky)
    {
        l.direction = s.point;
        l.distance = 1e30;
        l.radiance = environmentRadiance(frame, s.point);
    }
    else if (s.light < frame.lightCount && frame.lights[s.light].type == kLightDirectional)
    {
        LightRecord light = frame.lights[s.light];
        l.distance = 1e30;
        if (light.radius <= 0.0)
        {
            l.direction = -light.direction;
            l.radiance = light.color * light.intensity;
        }
        else
        {
            l.direction = s.point;
            float cosAngle = dot(s.point, -light.direction);
            l.radiance = 1.0 - cosAngle > diskCapHeight(light) ? float3(0.0) : diskRadiance(light, cosAngle);
        }
    }
    else
    {
        float3 toLight = s.point - position;
        float d2 = dot(toLight, toLight);
        if (d2 <= 1e-12)
        {
            return l;
        }
        float distance = sqrt(d2);
        l.direction = toLight / distance;
        l.distance = distance * 0.999; // Stop short of the emitter's own surface (its proxy).
        if (s.light >= frame.lightCount)
        {
            float cosLight = dot(unpackOctahedral(s.normal), -l.direction);
            cosLight = (s.normal & 1u) != 0 ? abs(cosLight) : cosLight;
            l.geometry = max(cosLight, 0.0) / d2;
            l.radiance = s.radiance * l.geometry;
        }
        else
        {
            LightRecord light = frame.lights[s.light];
            if (light.type == kLightRect)
            {
                float cosLight = dot(-l.direction, light.direction);
                l.geometry = max(cosLight, 0.0) / d2;
                l.radiance = light.color * light.intensity * l.geometry;
            }
            else if (light.radius <= 0.0)
            {
                l.radiance = light.color * spotEmission(light, -l.direction) * (light.intensity / d2);
            }
            else
            {
                float3 outward = normalize(position - light.position);
                float cosLight = dot(normalize(s.point - light.position), -l.direction);
                float3 emitted = light.color * spotEmission(light, outward) *
                                 (light.intensity / (kPi * light.radius * light.radius));
                l.geometry = max(cosLight, 0.0) / d2;
                l.radiance = emitted * l.geometry;
            }
        }
    }
    return l;
}

// The reflected radiance of `s`, whose light at `r` is `incident`.
DiEval evaluateIncident(FrameConstants* frame, DiSample s, IncidentLight incident, DiReceiver r)
{
    DiEval e;
    e.value = float3(0.0);
    e.diffuse = float3(0.0);
    e.specular = float3(0.0);
    e.direction = incident.direction;
    e.distance = incident.distance;
    e.maxArea = 1e30;
    // The toon passes shade the key light on toon receivers (docs/rendering.md §4.6). Leaving it out
    // of the target keeps the resampling unbiased.
    if (!r.valid || (r.toon && s.light == frame.toonKey) || all(incident.radiance <= 0.0) ||
        (dot(e.direction, r.geometric) <= 0.0 && !transmitsDiffuse(r.lobes)))
    {
        return e;
    }
    BsdfLobes lobes = s.light == kDiLightSky ? skyLobes(frame, r, e.direction) : directLobes(r);
    BsdfValue f = evaluateLobes(lobes, r.material.normal, r.v, e.direction);
    e.diffuse = f.diffuse * incident.radiance;
    e.specular = f.specular * incident.radiance;
    e.value = e.diffuse + e.specular;
    if (incident.geometry > 0.0)
    {
        float reflected = max(luminance(e.value), 1e-30);
        e.maxArea = min(kPi, luminance(incident.radiance) / reflected) / incident.geometry;
    }
    return e;
}

DiEval evaluateSample(FrameConstants* frame, DiSample s, DiReceiver r)
{
    return evaluateIncident(frame, s, incidentLight(frame, s, r.position), r);
}

// The area of the emitter that `s`, on one with an area, lies on: of a mesh that of its triangle.
float emitterArea(FrameConstants* frame, DiSample s)
{
    if (s.light >= frame.lightCount)
    {
        float selection;
        EmissiveTriangle record = resolveEmitterTriangle(frame, 1.0, s.light, selection);
        EmitterTriangle t = loadEmitterTriangle(frame, record.instance, record.primitive);
        return 0.5 * length(cross(t.p1 - t.p0, t.p2 - t.p0));
    }
    LightRecord light = frame.lights[s.light];
    return light.type == kLightRect ? rectArea(light) : 4.0 * kPi * light.radius * light.radius;
}

// The weight of the reservoir's sample, whose light at the receiver is `e`. Beside an emitter that touches the surface
// the light of a sample has no bound, and single pixels along the edge outshone the emitter for a frame. The bound is
// that of the emitter alone: the weight of one that is seldom drawn is large by right, and a bound on the whole weight
// took most of the light of small lamps from the walls behind them.
float boundedWeight(FrameConstants* frame, DiReservoir reservoir, DiEval e)
{
    return reservoir.weight <= e.maxArea ? reservoir.weight
                                         : reservoir.weight * min(1.0, e.maxArea / emitterArea(frame, reservoir.sample));
}

// The target function p̂: luminance of the unshadowed contribution.
float targetPdf(FrameConstants* frame, DiSample s, DiReceiver r)
{
    return luminance(evaluateSample(frame, s, r).value);
}

// Converts a solid-angle pdf at `x` into the measure of `s`, a sample on a surface.
float toSampleMeasure(FrameConstants* frame, DiSample s, float3 x, float solidAnglePdf)
{
    float3 toLight = s.point - x;
    float d2 = dot(toLight, toLight);
    float3 l = toLight * rsqrt(max(d2, 1e-24));
    float3 n;
    if (s.light >= frame.lightCount)
    {
        n = unpackOctahedral(s.normal);
    }
    else if (frame.lights[s.light].type == kLightRect)
    {
        n = frame.lights[s.light].direction;
    }
    else
    {
        n = normalize(s.point - frame.lights[s.light].position);
    }
    return solidAnglePdf * abs(dot(n, l)) / max(d2, 1e-24);
}

// Pdf with which DI light sampling (tile presampling plus the receiver's finish) produces `s` from `x`,
// selection included.
float lightSamplePdf(FrameConstants* frame, DiSample s, float3 x)
{
    if (s.light == kDiLightNone)
    {
        return 0.0;
    }
    if (s.light >= frame.lightCount)
    {
        // Presampled uniformly by area (di_presample.slang): already in the sample's measure.
        float selection;
        EmissiveTriangle record = resolveEmitterTriangle(frame, 1.0, s.light, selection);
        EmitterTriangle t = loadEmitterTriangle(frame, record.instance, record.primitive);
        return selection * 2.0 / length(cross(t.p1 - t.p0, t.p2 - t.p0));
    }
    LightRecord light = frame.lights[s.light];
    float selection = frame.emitters[s.light].pdf;
    if (light.radius <= 0.0 && light.type != kLightRect)
    {
        return selection; // Punctual: discrete.
    }
    if (light.type == kLightRect)
    {
        return selection / rectArea(light);
    }
    float cap = sphereCapHeight(light.radius, length(light.position - x));
    return toSampleMeasure(frame, s, x, selection / (2.0 * kPi * cap));
}

// Pdf with which the BSDF candidate produces `s` at `r`, in the sample's measure.
float bsdfSamplePdf(FrameConstants* frame, DiSample s, DiReceiver r, float3 direction)
{
    if (s.light == kDiLightNone)
    {
        return 0.0;
    }
    if (s.light < frame.lightCount && frame.lights[s.light].radius <= 0.0 &&
        frame.lights[s.light].type != kLightRect)
    {
        return 0.0; // Delta lights are never hit.
    }
    float pdf = lobesPdf(r.lobes, r.material.normal, r.v, direction);
    return toSampleMeasure(frame, s, r.position, pdf);
}

// --- Streaming resampling ---

// Never adds a non-positive or unordered weight.
bool streamWeight(inout float weightSum, float w, float u)
{
    bool valid = w > 0.0;
    weightSum = select(valid, weightSum + w, weightSum);
    return select(valid, !(u * weightSum >= w), false);
}

struct DiStream
{
    DiReservoir reservoir;
    float weightSum;
    float target; // p̂ of the selected sample at the receiver being resampled for.

    __init()
    {
        reservoir = emptyReservoir();
        weightSum = 0.0;
        target = 0.0;
    }

    // Adds `s` with resampling weight `w`; returns true when it becomes the selected sample.
    [mutating]
    bool add(DiSample s, float w, float targetValue, float u)
    {
        bool take = streamWeight(weightSum, w, u);
        reservoir.sample = select(take, s, reservoir.sample);
        target = select(take, targetValue, target);
        return take;
    }

    // Unbiased contribution weight W = (sum of weights) / p̂(selected).
    DiReservoir finish()
    {
        DiReservoir r = reservoir;
        r.weight = target > 0.0 ? weightSum / target : 0.0;
        return select(r.weight <= 0.0, emptyReservoir(), r);
    }
};
