// SPDX-License-Identifier: Apache-2.0
// Ray-traced subsurface scattering (docs/rendering.md §14): disk-projection sampling of the Burley
// normalized-diffusion profile (Christensen and Burley 2015), shared by the reference path tracer
// and the real-time `subsurface` pass. A probe picks an exit point x_i near the entry point x_o on
// the same instance; light leaves x_i through a unit-albedo Lambert lobe, and the diffuse albedo
// of x_o scales the result (the real-time pass demodulates by it).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/material.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/trace.slang";

// Probe radius in units of the widest channel's d: the profile keeps under 0.1 % of its energy
// beyond it.
static const float kSubsurfaceRadiusScale = 20.0;
// Axis choice: the shading normal, then the two tangents.
static const float3 kSubsurfaceAxisProbability = float3(0.5, 0.25, 0.25);

// Burley's d per channel from the mean free path and the surface albedo (the searchlight fit).
float3 burleyShape(float3 meanFreePath, float3 albedo)
{
    float3 a = saturate(albedo);
    float3 s = 1.85 - a + 7.0 * pow(abs(a - 0.8), float3(3.0));
    return max(meanFreePath / s, float3(1e-5));
}

// The profile divided by the albedo, per unit area at distance r: integrates to 1 over the plane.
float3 burleyProfile(float3 d, float r)
{
    r = max(r, 1e-6);
    return (exp(-r / d) + exp(-r / (3.0 * d))) / (8.0 * kPi * d * r);
}

// Pdf of r for one channel: the profile times 2 pi r.
float burleyRadialPdf(float d, float r)
{
    return (exp(-r / d) + exp(-r / (3.0 * d))) / (4.0 * d);
}

// Samples r exactly: a quarter of the profile decays over d, the rest over 3d.
float sampleBurleyRadius(float d, float2 u)
{
    float l = -log(max(1.0 - u.y, 1e-7));
    return u.x < 0.25 ? d * l : 3.0 * d * l;
}

struct SubsurfaceFrame
{
    float3 position; // x_o, camera-relative.
    float3 axes[3];  // Shading normal, tangent, bitangent.
    float3 d;        // Burley d per channel.
    float maxRadius;
    uint instance;
};

SubsurfaceFrame subsurfaceFrame(float3 position, float3 normal, float3 meanFreePath, float3 baseColor, uint instance)
{
    SubsurfaceFrame f;
    f.position = position;
    f.axes[0] = normal;
    basis(normal, f.axes[1], f.axes[2]);
    f.d = burleyShape(meanFreePath, baseColor);
    f.maxRadius = kSubsurfaceRadiusScale * max(max(f.d.x, f.d.y), f.d.z);
    f.instance = instance;
    return f;
}

// Area pdf of reaching exit point `x` with outward geometric normal `ng`: every axis and channel
// that could have produced it.
float subsurfacePdf(SubsurfaceFrame f, float3 x, float3 ng)
{
    float3 delta = x - f.position;
    float pdf = 0.0;
    [unroll]
    for (uint a = 0; a < 3; ++a)
    {
        float height = dot(delta, f.axes[a]);
        float r = length(delta - height * f.axes[a]);
        if (r >= f.maxRadius || height * height > f.maxRadius * f.maxRadius - r * r)
        {
            continue;
        }
        float radial = (burleyRadialPdf(f.d.x, r) + burleyRadialPdf(f.d.y, r) + burleyRadialPdf(f.d.z, r)) / 3.0;
        pdf += kSubsurfaceAxisProbability[a] * radial / (2.0 * kPi * max(r, 1e-6)) * abs(dot(ng, f.axes[a]));
    }
    return pdf;
}

struct SubsurfaceExit
{
    Surface surface; // Normals face outward; the caller evaluates the material if it needs it.
    float3 weight;   // Profile over pdf, per channel; the albedo of x_o is not included.
};

// Traces one probe through a disk around x_o and picks one hit on the same instance uniformly.
// Returns false when the probe misses the instance.
bool sampleSubsurfaceExit(FrameConstants* frame, SubsurfaceFrame f, inout Random random, out SubsurfaceExit exit)
{
    exit = (SubsurfaceExit)0;
    float3 u = float3(random.next(), random.next2());
    uint axis = u.x < 0.5 ? 0 : (u.x < 0.75 ? 1 : 2);
    float3 n = f.axes[axis];
    float3 t = f.axes[(axis + 1) % 3];
    float3 b = f.axes[(axis + 2) % 3];
    uint channel = min(uint(random.next() * 3.0), 2u);
    float r = sampleBurleyRadius(f.d[channel], u.yz);
    if (r >= f.maxRadius)
    {
        return false;
    }
    float phi = 2.0 * kPi * random.next();
    float height = sqrt(f.maxRadius * f.maxRadius - r * r);

    RayDesc ray;
    ray.Origin = f.position + (t * cos(phi) + b * sin(phi)) * r + n * height;
    ray.Direction = -n;
    ray.TMin = 0.0;
    ray.TMax = 2.0 * height;
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> query;
    query.TraceRayInline(gAccelerationStructures[NonUniformResourceIndex(frame.tlas)], RAY_FLAG_FORCE_NON_OPAQUE,
                         kTlasMaskSubsurface, ray);
    uint count = 0;
    uint primitive = 0;
    float2 barycentrics = float2(0.0);
    // Never commits: every candidate on the segment is visited.
    while (query.Proceed())
    {
        if (query.CandidateInstanceID() != f.instance)
        {
            continue;
        }
        ++count;
        if (random.next() * float(count) < 1.0)
        {
            primitive = query.CandidatePrimitiveIndex();
            barycentrics = query.CandidateTriangleBarycentrics();
        }
    }
    if (count == 0)
    {
        return false;
    }
    InstanceRecord record = frame.instances[f.instance];
    MeshRecord mesh = frame.meshes[record.mesh];
    uint3 indices = primitiveIndices(mesh, record.blasLod, primitive);
    float3 w = float3(1.0 - barycentrics.x - barycentrics.y, barycentrics.x, barycentrics.y);
    Surface s = interpolateSurface(frame, f.instance, indices, w, ray.Direction);
    if (!s.frontFace)
    {
        s = interpolateSurface(frame, f.instance, indices, w, -ray.Direction);
    }
    float pdf = subsurfacePdf(f, s.position, s.geometricNormal);
    if (pdf <= 0.0)
    {
        return false;
    }
    exit.surface = s;
    exit.weight = float(count) * burleyProfile(f.d, length(s.position - f.position)) / pdf;
    return true;
}

// One NEE sample of the light a unit-albedo Lambert lobe at `x` sends out.
float3 lambertDirect(FrameConstants* frame, Surface x, float3 n, inout Random random)
{
    uint kind;
    LightSample ls = sampleEmitters(frame, x.position, float3(random.next(), random.next2()), kind);
    float cosine = dot(n, ls.direction);
    if (!ls.valid || cosine <= 0.0 || dot(ls.direction, x.geometricNormal) <= 0.0)
    {
        return float3(0.0);
    }
    float3 origin = offsetRayOrigin(x.position, x.geometricNormal);
    float4 ray = rayToEnd(origin, x.position, ls.direction, ls.distance);
    return ls.value * (cosine / kPi) * shadowTransmittance(frame, origin, ray.xyz, ray.w, ls.mirrorLight);
}
