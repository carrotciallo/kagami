// SPDX-License-Identifier: Apache-2.0
// Light selection and emissive triangles (docs/rendering.md §3.4, §4.1), shared by the real-time
// direct pass and the reference path tracer:
// - selection: fixed probabilities pick one directional light (uniformly) or the sky; the rest
//   goes to a Vose alias table over the finite emitters (FrameConstants::emitters: the lights,
//   then the emissive triangles), weighted by power;
// - sky (atmosphere mode): the importance map of common/atmosphere.slang;
// - emissive triangles: spherical-triangle sampling (Arvo 1995), falling back to uniform area
//   sampling when area / d^2 < 1e-4, where the angle sum loses precision. A triangle emits from
//   its front face, or both faces when its material is double-sided.
// Every pdf returned here is a solid-angle pdf that includes the selection probability, so the
// emitterHitPdf of a BSDF-sampled hit matches what sampleEmitters would have produced.

import "kagami/shader_lib/scene.slang";
import "common/atmosphere.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/sampling.slang";

static const uint kEmitterNone = 0;
static const uint kEmitterLight = 1;    // lights[] (directional, spot, rect).
static const uint kEmitterTriangle = 2; // An emissive triangle.
static const uint kEmitterSky = 3;

// Below this `area / d²`, triangles are area-sampled. Arvo's construction takes the small solid
// angle as a difference of angles near 0 and pi, and the GPU's acos/sin/cos (Vulkan allows
// ~2^-11 absolute error) bias it: at 1e-4 the 1000-emissive-triangle scene rendered 8 % off.
static const float kSphericalTriangleMinSolidAngle = 1e-2;

float powerHeuristic(float a, float b)
{
    float a2 = a * a;
    return a2 / max(a2 + b * b, 1e-30);
}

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

// Emitted radiance of an NEE-emitter surface towards the ray that found it.
float3 surfaceEmission(FrameConstants* frame, Surface s, MaterialSample m)
{
    bool doubleSided = (frame.materials[s.material].flags & kMaterialDoubleSided) != 0;
    return s.frontFace || doubleSided ? m.emission : float3(0.0);
}

LightSample sampleEmissiveTriangle(FrameConstants* frame, EmissiveTriangle record, float3 p, float2 u)
{
    LightSample ls;
    ls.direction = float3(0.0, 0.0, 1.0);
    ls.distance = 0.0;
    ls.value = float3(0.0);
    ls.pdf = 0.0;
    ls.valid = false;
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

// Logical triangle IDs remain stable across flat and two-level selection. In two-level
// mode emissiveTriangles stores (instance, shared triangle-table offset), ordered by base ID.
EmissiveTriangle resolveEmitterTriangle(FrameConstants* frame, uint id, out float selection)
{
    if (frame.meshEmitters == nullptr)
    {
        selection = frame.finiteProbability * frame.emitters[id].pdf;
        return frame.emissiveTriangles[id - frame.lightCount];
    }
    uint triangle = id - frame.lightCount;
    uint lo = 0, hi = frame.emitterCount - frame.lightCount;
    while (lo + 1 < hi)
    {
        uint mid = lo + (hi - lo) / 2;
        uint instance = frame.emissiveTriangles[mid].instance;
        if (frame.instances[instance].emitter <= triangle)
            lo = mid;
        else
            hi = mid;
    }
    EmissiveTriangle emitter = frame.emissiveTriangles[lo];
    uint primitive = triangle - frame.instances[emitter.instance].emitter;
    selection = frame.finiteProbability * frame.emitters[frame.lightCount + lo].pdf *
                frame.meshEmitters[emitter.primitive + primitive].pdf;
    emitter.primitive = primitive;
    return emitter;
}

struct SelectedEmitter
{
    uint id;                   // Logical light or emissive-triangle alias ID.
    EmissiveTriangle triangle; // (instance, primitive) when id >= frame.lightCount.
    float selection;           // Full finite selection probability when id >= frame.lightCount.
};

SelectedEmitter selectFiniteEmitter(FrameConstants* frame, float x)
{
    SelectedEmitter result;
    result.triangle.instance = 0;
    result.triangle.primitive = 0;
    result.selection = 0.0;

    float y = saturate(x / frame.finiteProbability) * float(frame.emitterCount);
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
    if (frame.meshEmitters == nullptr)
    {
        result.triangle = frame.emissiveTriangles[index - frame.lightCount];
        result.selection = frame.finiteProbability * frame.emitters[index].pdf;
        return result;
    }

    // Each alias interval is uniform conditional on the returned emitter; remap the
    // residual to select a mesh triangle without consuming the barycentric uniforms.
    // saturate() guards rounding near threshold 0/1; note that the alias branch loses
    // fp32 mantissa precision when threshold is very close to 1.
    float outerPdf = frame.emitters[index].pdf;
    float residual = keep ? f / entry.threshold
                          : (f - entry.threshold) / (1.0 - entry.threshold);
    EmissiveTriangle emitter = frame.emissiveTriangles[index - frame.lightCount];
    InstanceRecord instance = frame.instances[emitter.instance];
    uint count = frame.meshes[instance.mesh].triangleCount;
    float z = min(saturate(residual), 0.99999994) * float(count);
    uint inner = min(uint(z), count - 1);
    AliasEntry conditional = frame.meshEmitters[emitter.primitive + inner];
    uint primitive = z - float(inner) < conditional.threshold ? inner : conditional.alias;
    result.id = frame.lightCount + instance.emitter + primitive;
    result.triangle.instance = emitter.instance;
    result.triangle.primitive = primitive;
    result.selection = frame.finiteProbability * outerPdf *
                       frame.meshEmitters[emitter.primitive + primitive].pdf;
    return result;
}

// Selection probability of lights[index].
float lightSelectionPdf(FrameConstants* frame, uint index)
{
    if (index < frame.directionalCount)
    {
        return frame.directionalProbability / float(frame.directionalCount);
    }
    return frame.finiteProbability * frame.emitters[index].pdf;
}

// Full solid-angle pdf of sampleEmitters producing a BSDF-sampled hit at `q` on `primitive` of
// an emitter instance, seen from `p`.
float emissiveHitPdf(FrameConstants* frame, uint instance, uint primitive, float3 p, float3 q)
{
    uint entry = frame.lightCount + frame.instances[instance].emitter + primitive;
    float selection;
    resolveEmitterTriangle(frame, entry, selection);
    return selection * emissiveTrianglePdf(loadEmitterTriangle(frame, instance, primitive), p, q);
}

bool isEmitterInstance(FrameConstants* frame, uint instance)
{
    return frame.instances[instance].emitter != kInvalidInstance;
}

// One NEE sample from p (§4.1): `u.x` selects, `u.yz` samples within the emitter. The returned
// value and pdf include the selection probability; `kind` reports what was selected.
LightSample sampleEmitters(FrameConstants* frame, float3 p, float3 u, out uint kind)
{
    LightSample none;
    none.direction = float3(0.0, 0.0, 1.0);
    none.distance = 0.0;
    none.value = float3(0.0);
    none.pdf = 0.0;
    none.valid = false;
    kind = kEmitterNone;
    float x = u.x;
    uint index;
    if (x < frame.directionalProbability)
    {
        index = min(uint(x / frame.directionalProbability * float(frame.directionalCount)),
                    frame.directionalCount - 1);
    }
    else
    {
        x -= frame.directionalProbability;
        if (x < frame.skyProbability)
        {
            kind = kEmitterSky;
            float3 d = sampleSkyDirection(frame.sky, u.yz);
            float pdf = frame.skyProbability * skyDirectionPdf(frame.sky, d);
            if (pdf <= 0.0)
            {
                return none;
            }
            LightSample ls;
            ls.direction = d;
            ls.distance = 1e30;
            ls.pdf = pdf;
            ls.value = atmosphereRadiance(frame.sky, d) / pdf;
            ls.valid = true;
            return ls;
        }
        x -= frame.skyProbability;
        if (frame.finiteProbability <= 0.0 || frame.emitterCount == 0)
        {
            return none;
        }
        SelectedEmitter picked = selectFiniteEmitter(frame, x);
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
    float selection = lightSelectionPdf(frame, index);
    LightSample ls = sampleLight(frame.lights[index], p, u.yz);
    ls.value /= selection;
    ls.pdf *= selection;
    return ls;
}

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
