// SPDX-License-Identifier: Apache-2.0
// Light selection and emissive triangles (docs/rendering.md §3.4, §4.1), shared by the real-time
// direct pass and the reference path tracer:
// - selection: fixed probabilities pick one directional light (uniformly) or the sky; the rest
//   goes to a Vose alias table over the finite emitters (FrameConstants::emitters: the lights,
//   then the emissive instances), weighted by power, and for an instance on to its mesh's table
//   over the triangles, weighted by area;
// - sky (the atmosphere or an environment map): common/environment.slang;
// - emissive triangles: spherical-triangle sampling (Arvo 1995), falling back to uniform area
//   sampling when area / d^2 < kSphericalTriangleMinSolidAngle, where the angle sum loses
//   precision. A triangle emits from its front face, or both faces when its material is
//   double-sided.
// Every pdf returned here is a solid-angle pdf that includes the selection probability, so the
// emitterHitPdf of a BSDF-sampled hit matches what sampleEmitters would have produced.

import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/environment.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/mirror_lights.slang";
import "common/random.slang";
import "common/sampling.slang";

static const uint kEmitterNone = 0;
static const uint kEmitterLight = 1;    // lights[] (directional, spot, rect).
static const uint kEmitterTriangle = 2; // An emissive triangle.
static const uint kEmitterSky = 3;

// Below this `area / d²`, triangles are area-sampled. Arvo's construction takes the small solid
// angle as a difference of angles near 0 and pi, and the GPU's acos/sin/cos (Vulkan allows
// ~2^-11 absolute error) bias it: at 1e-4 the 1000-emissive-triangle scene rendered 8 % off.
static const float kSphericalTriangleMinSolidAngle = 1e-2;

// Selection probabilities of the emitter groups; they sum to 1, or 0 without emitters.
struct EmitterMix
{
    float directional;
    float sky;
    float finite;
};

// The frame-wide ones, for points without a learned mix (common/light_mix.slang).
EmitterMix frameMix(FrameConstants* frame)
{
    return { frame.directionalProbability, frame.skyProbability, frame.finiteProbability };
}

float powerHeuristic(float a, float b)
{
    float a2 = a * a;
    return a2 / max(a2 + b * b, 1e-30);
}

// A triangle of an emissive instance, by its LOD0 primitive index.
struct EmissiveTriangle
{
    uint instance;
    uint primitive;
};

struct EmitterTriangle
{
    float3 p0;
    float3 p1;
    float3 p2;
    uint3 indices;
    uint instance;
};

EmitterTriangle loadEmitterTriangle(FrameConstants* frame, uint instance, uint primitive)
{
    InstanceRecord record = frame.instances[instance];
    MeshRecord mesh = frame.meshes[record.mesh];
    EmitterTriangle t;
    t.indices = primitiveIndices(mesh, 0, primitive); // EmissiveTriangle indexes LOD0
    t.p0 = transformPoint(record.objectToWorld, mesh.vertices[t.indices.x].position);
    t.p1 = transformPoint(record.objectToWorld, mesh.vertices[t.indices.y].position);
    t.p2 = transformPoint(record.objectToWorld, mesh.vertices[t.indices.z].position);
    t.instance = instance;
    return t;
}

// The triangle seen from `p` as a spherical triangle ABC with angle alpha at A.
struct SphericalTriangle
{
    float3 a;
    float3 b;
    float3 c;
    float alpha;
    float solidAngle;
    bool valid;
};

// True when `t` is sampled by solid angle from `p` (checked before any acos, §4.1).
bool useSphericalSampling(EmitterTriangle t, float3 p)
{
    float3 centroid = (t.p0 + t.p1 + t.p2) * (1.0 / 3.0) - p;
    float area = 0.5 * length(cross(t.p1 - t.p0, t.p2 - t.p0));
    return area >= kSphericalTriangleMinSolidAngle * dot(centroid, centroid);
}

SphericalTriangle sphericalTriangle(EmitterTriangle t, float3 p)
{
    SphericalTriangle s;
    s.a = normalize(t.p0 - p);
    s.b = normalize(t.p1 - p);
    s.c = normalize(t.p2 - p);
    float3 nab = cross(s.a, s.b);
    float3 nbc = cross(s.b, s.c);
    float3 nca = cross(s.c, s.a);
    s.valid = dot(nab, nab) > 1e-14 && dot(nbc, nbc) > 1e-14 && dot(nca, nca) > 1e-14;
    nab = normalize(nab);
    nbc = normalize(nbc);
    nca = normalize(nca);
    s.alpha = acos(clamp(dot(nab, -nca), -1.0, 1.0));
    float beta = acos(clamp(dot(nbc, -nab), -1.0, 1.0));
    float gamma = acos(clamp(dot(nca, -nbc), -1.0, 1.0));
    s.solidAngle = s.alpha + beta + gamma - kPi;
    s.valid = s.valid && s.solidAngle > 0.0;
    return s;
}

// Arvo 1995: a direction uniformly distributed over the spherical triangle.
float3 sampleSphericalTriangle(SphericalTriangle s, float2 u)
{
    float areaHat = u.x * s.solidAngle;
    float sinPhi = sin(areaHat - s.alpha);
    float cosPhi = cos(areaHat - s.alpha);
    float cosAlpha = cos(s.alpha);
    float sinAlpha = sin(s.alpha);
    float uu = cosPhi - cosAlpha;
    float vv = sinPhi + sinAlpha * dot(s.a, s.b);
    float q = ((vv * cosPhi - uu * sinPhi) * cosAlpha - vv) / ((vv * sinPhi + uu * cosPhi) * sinAlpha);
    q = clamp(q, -1.0, 1.0);
    float3 cHat = q * s.a + sqrt(max(1.0 - q * q, 0.0)) * normalize(s.c - dot(s.c, s.a) * s.a);
    float z = 1.0 - u.y * (1.0 - dot(cHat, s.b));
    return z * s.b + sqrt(max(1.0 - z * z, 0.0)) * normalize(cHat - dot(cHat, s.b) * s.b);
}

// Solid-angle pdf of `t` producing the point `q` seen from `p` (selection excluded).
float emissiveTrianglePdf(EmitterTriangle t, float3 p, float3 q)
{
    if (useSphericalSampling(t, p))
    {
        SphericalTriangle s = sphericalTriangle(t, p);
        return s.valid ? 1.0 / s.solidAngle : 0.0;
    }
    float3 n = cross(t.p1 - t.p0, t.p2 - t.p0);
    float twiceArea = length(n);
    float3 toPoint = q - p;
    float d2 = dot(toPoint, toPoint);
    float cosLight = abs(dot(n, toPoint)) / (twiceArea * sqrt(d2));
    return cosLight > 0.0 ? d2 / (0.5 * twiceArea * cosLight) : 0.0;
}

// Emitted radiance of an NEE-emitter surface towards the ray that found it: none from the holes of
// a cut-out surface, which light samples also land in.
float3 surfaceEmission(FrameConstants* frame, Surface s, MaterialSample m)
{
    MaterialRecord record = frame.materials[s.material];
    bool hole = (record.flags & kMaterialAlphaModeMask) == kAlphaModeMask && m.alpha < alphaCutoff(record);
    bool facing = s.frontFace || (record.flags & kMaterialDoubleSided) != 0;
    return facing && !hole ? m.emission : float3(0.0);
}

LightSample sampleEmissiveTriangle(FrameConstants* frame, EmissiveTriangle record, float3 p, float2 u)
{
    LightSample ls = noLightSample();
    EmitterTriangle t = loadEmitterTriangle(frame, record.instance, record.primitive);
    float3 direction;
    if (useSphericalSampling(t, p))
    {
        SphericalTriangle s = sphericalTriangle(t, p);
        if (!s.valid)
        {
            return ls;
        }
        direction = sampleSphericalTriangle(s, u);
    }
    else
    {
        float su = sqrt(u.x);
        float3 q = t.p0 * (1.0 - su) + t.p1 * (u.y * su) + t.p2 * (su * (1.0 - u.y));
        direction = normalize(q - p);
    }
    float3 n = cross(t.p1 - t.p0, t.p2 - t.p0);
    float facing = dot(direction, n);
    if (any(isnan(direction)) || abs(facing) <= 1e-12)
    {
        return ls;
    }
    float distance = dot(t.p0 - p, n) / facing;
    if (!(distance > 0.0))
    {
        return ls;
    }
    float3 w = rayBarycentrics(p, direction, t.p0, t.p1, t.p2);
    Surface s = interpolateSurface(frame, t.instance, t.indices, saturate(w), direction);
    float3 radiance = surfaceEmission(frame, s, evaluateMaterial(frame, s, 0.0));
    ls.pdf = emissiveTrianglePdf(t, p, p + direction * distance);
    if (ls.pdf <= 0.0 || all(radiance <= 0.0))
    {
        return ls;
    }
    ls.direction = direction;
    ls.distance = distance * 0.999; // Stop short of the emitter itself.
    ls.value = radiance / ls.pdf;
    ls.valid = true;
    return ls;
}

// The emissive triangle of light id `id` (>= frame.lightCount) and its full selection probability.
// The search over the emissive instances costs two loads per step: samples that need only a
// property of the triangle should carry it (DiSample::normal).
EmissiveTriangle resolveEmitterTriangle(FrameConstants* frame, float finite, uint id, out float selection)
{
    uint number = id - frame.lightCount;
    uint lo = 0;
    uint hi = frame.emitterCount - frame.lightCount;
    while (lo + 1 < hi)
    {
        uint mid = lo + (hi - lo) / 2;
        if (frame.emissiveInstances[mid].firstTriangle <= number)
        {
            lo = mid;
        }
        else
        {
            hi = mid;
        }
    }
    EmissiveInstance emitter = frame.emissiveInstances[lo];
    EmissiveTriangle t;
    t.instance = emitter.instance;
    t.primitive = number - emitter.firstTriangle;
    selection = finite * frame.emitters[frame.lightCount + lo].pdf *
                frame.meshEmitters[emitter.meshEntries + t.primitive].pdf;
    return t;
}

struct SelectedEmitter
{
    uint id;                   // lights[] index, or lightCount + the number of an emissive triangle.
    EmissiveTriangle triangle; // When id >= frame.lightCount.
    float selection;           // Full finite selection probability when id >= frame.lightCount.
};

SelectedEmitter selectFiniteEmitter(FrameConstants* frame, float finite, float x)
{
    SelectedEmitter result;
    result.triangle.instance = 0;
    result.triangle.primitive = 0;
    result.selection = 0.0;

    float y = saturate(x / finite) * float(frame.emitterCount);
    uint index = min(uint(y), frame.emitterCount - 1);
    AliasEntry entry = frame.emitters[index];
    float f = clamp(y - float(index), 0.0, 0.99999994);
    bool keep = f < entry.threshold;
    index = keep ? index : entry.alias;
    result.id = index;
    if (index < frame.lightCount)
    {
        return result;
    }
    // Within the kept or alias part of its interval `f` is uniform again: remapped, it selects the
    // mesh triangle. Its precision is what the outer selection left of fp32, so a mesh with more
    // triangles than that resolves is sampled at an even subset of them.
    float residual = keep ? f / entry.threshold : (f - entry.threshold) / (1.0 - entry.threshold);
    EmissiveInstance emitter = frame.emissiveInstances[index - frame.lightCount];
    uint count = frame.meshes[frame.instances[emitter.instance].mesh].triangleCount;
    float z = min(saturate(residual), 0.99999994) * float(count);
    uint inner = min(uint(z), count - 1);
    AliasEntry conditional = frame.meshEmitters[emitter.meshEntries + inner];
    uint primitive = z - float(inner) < conditional.threshold ? inner : conditional.alias;
    result.id = frame.lightCount + emitter.firstTriangle + primitive;
    result.triangle.instance = emitter.instance;
    result.triangle.primitive = primitive;
    result.selection = finite * frame.emitters[index].pdf *
                       frame.meshEmitters[emitter.meshEntries + primitive].pdf;
    return result;
}

// The mirror lights that can reach `p`, a bit each.
uint mirrorLightsAt(FrameConstants* frame, float3 p)
{
    uint reaching = 0;
    for (uint i = 0; i < frame.mirrorLightCount; ++i)
    {
        MirrorLight m = frame.mirrorLights[i];
        float distance;
        float total;
        reaching |= reachesMirrorLight(frame, m, p, -m.direction, 1.01 * frame.lights[m.light].radius, distance, total)
                        ? 1u << i
                        : 0u;
    }
    return reaching;
}

// Selection probability of lights[index] at `p`.
float lightSelectionPdf(FrameConstants* frame, EmitterMix mix, float3 p, uint index)
{
    if (index < frame.directionalCount)
    {
        return mix.directional / float(frame.directionalCount + countbits(mirrorLightsAt(frame, p)));
    }
    return mix.finite * frame.emitters[index].pdf;
}

// Full solid-angle pdf of sampleEmitters, with `finite` its EmitterMix::finite, producing a
// BSDF-sampled hit at `q` on `primitive` of an emitter instance, seen from `p`.
float emissiveHitPdf(FrameConstants* frame, float finite, uint instance, uint primitive, float3 p, float3 q)
{
    uint entry = frame.lightCount + frame.instances[instance].emitter + primitive;
    float selection;
    resolveEmitterTriangle(frame, finite, entry, selection);
    return selection * emissiveTrianglePdf(loadEmitterTriangle(frame, instance, primitive), p, q);
}

bool isEmitterInstance(FrameConstants* frame, uint instance)
{
    return frame.instances[instance].emitter != kInvalidInstance;
}

// One NEE sample from p (§4.1): `u.x` selects, `u.yz` samples within the emitter. The returned
// value and pdf include the selection probability; `kind` reports what was selected.
LightSample sampleEmitters(FrameConstants* frame, EmitterMix mix, float3 p, float3 u, out uint kind)
{
    LightSample none = noLightSample();
    kind = kEmitterNone;
    float x = u.x;
    uint index;
    if (x < mix.directional)
    {
        // Uniformly among the directional lights and those of their images that `p` sees.
        uint images = mirrorLightsAt(frame, p);
        uint choices = frame.directionalCount + countbits(images);
        index = min(uint(x / mix.directional * float(choices)), choices - 1);
        if (index >= frame.directionalCount)
        {
            for (uint skip = index - frame.directionalCount; skip > 0; --skip)
            {
                images &= images - 1;
            }
            kind = kEmitterLight;
            LightSample ls = sampleMirrorLight(frame, firstbitlow(images), p, u.yz);
            ls.value *= float(choices) / mix.directional;
            return ls;
        }
    }
    else
    {
        x -= mix.directional;
        if (x < mix.sky)
        {
            kind = kEmitterSky;
            SkySample s = sampleSky(frame, u.yz);
            float pdf = mix.sky * s.pdf;
            if (pdf <= 0.0)
            {
                return none;
            }
            LightSample ls = none;
            ls.direction = s.direction;
            ls.distance = 1e30;
            ls.pdf = pdf;
            ls.value = environmentRadiance(frame, s.direction) / pdf;
            ls.valid = true;
            return ls;
        }
        x -= mix.sky;
        if (mix.finite <= 0.0 || frame.emitterCount == 0)
        {
            return none;
        }
        SelectedEmitter picked = selectFiniteEmitter(frame, mix.finite, x);
        index = picked.id;
        if (index >= frame.lightCount)
        {
            kind = kEmitterTriangle;
            LightSample ls = sampleEmissiveTriangle(frame, picked.triangle, p, u.yz);
            ls.value /= picked.selection;
            ls.pdf *= picked.selection;
            return ls;
        }
    }
    kind = kEmitterLight;
    float selection = lightSelectionPdf(frame, mix, p, index);
    LightSample ls = sampleLight(frame.lights[index], p, u.yz);
    ls.value /= selection;
    ls.pdf *= selection;
    return ls;
}

LightSample sampleEmitters(FrameConstants* frame, float3 p, float3 u, out uint kind)
{
    return sampleEmitters(frame, frameMix(frame), p, u, kind);
}

// The lights of a surface fall into groups, the directional ones and others, whose sizes do not tell which of them are
// hidden. The strongest takes the first shadow ray. A weaker one gets a ray for certain when it would bring this share
// of the light that has arrived. With one ray for all, a lamp in the shadow of the sun got one in a thousand.
static const float kFurtherRayShare = 0.5;
// Exposed light too dark to be seen, which counts as arrived: in a street at night most lamps are hidden from most
// places, and the moon behind them is not worth a ray each.
static const float kUnseenExposed = 0.03;

// The probability of a ray towards lights that bring `brought` unless hidden, where `arrived` came from others. What
// one ray stands for stays within the share.
float rayChance(FrameConstants* frame, float brought, float arrived)
{
    return min(brought / (kFurtherRayShare * (arrived + brought + kUnseenExposed / frame.exposure)), 1.0);
}

// Light candidates per RIS estimate (§9.1): reactive pixels get little temporal accumulation, so
// one NEE sample, which picks between a sun and the sky at random, flickers.
static const uint kRisCandidates = 4;

// One of kRisCandidates emitter samples, kept in proportion to its unshadowed contribution (§4.3).
struct RisLight
{
    float3 contribution; // Of the kept sample, over its weight.
    float3 direction;
    float distance;
    uint mirrorLight;
    float weightSum;

    __init()
    {
        contribution = float3(0.0);
        direction = float3(0.0);
        distance = 0.0;
        mirrorLight = kNoMirrorLight;
        weightSum = 0.0;
    }

    [mutating]
    void add(LightSample ls, float3 sampleContribution, inout Random random)
    {
        float w = luminance(sampleContribution);
        if (!(w > 0.0) || !isfinite(w))
        {
            return;
        }
        weightSum += w;
        if (random.next() * weightSum < w)
        {
            contribution = sampleContribution / w;
            direction = ls.direction;
            distance = ls.distance;
            mirrorLight = ls.mirrorLight;
        }
    }

    float3 unshadowed()
    {
        return contribution * (weightSum / float(kRisCandidates));
    }
};

// Directional-light disks (suns) seen along `d` by the camera, which NEE does not cover.
float3 directionalDisks(FrameConstants* frame, float3 d)
{
    float3 radiance = float3(0.0);
    for (uint i = 0; i < frame.directionalCount; ++i)
    {
        LightHit hit;
        if (intersectLight(frame.lights[i], float3(0.0), d, hit))
        {
            radiance += hit.radiance;
        }
    }
    return radiance;
}
