// SPDX-License-Identifier: Apache-2.0
// Ray-traced acoustics (docs/audio.md §7): how much of each sound source reaches the listener, who
// is at the camera, straight through what is between them and by reflection. Every ray and path
// vertex writes a record of its own; the CPU sums them up (engine/renderer/src/acoustics.cpp).

import "kagami/shader_lib/passes.slang";
import "kagami/shader_lib/scene.slang";
import "common/acoustic_materials.slang";
import "common/geometry.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<AcousticsParams> gAcoustics;

static const float kSpeedOfSound = 343.0; // m/s
// Of the energy per metre: twice the amplitude's in engine/audio/src/mixer.cpp.
static const float3 kAirAbsorption = float3(0.0004, 0.0034, 0.0364);
// Reflections closer to a source than this do not get louder: 1/r² would make them fireflies.
static const float kMinReflectionDistance = 0.5;
static const float kGoldenRatio = 1.6180339887;
static const float kInaudible = 1e-8; // Energy: -80 dB.

float3 sphereDirection(float2 u)
{
    float z = 1.0 - 2.0 * u.x;
    float phi = 2.0 * kPi * u.y;
    float r = sqrt(max(1.0 - z * z, 0.0));
    return float3(r * cos(phi), r * sin(phi), z);
}

// Energy per band that passes everything between `origin` and `distance` along `direction`, except
// light proxies and the instances of `entity`. A closed solid has an outer surface where the
// segment enters and one where it leaves, but attenuates once: surfaces met from either side are
// multiplied up apart, and the lower product counts. Double-sided sheets belong to both.
float3 passedEnergy(FrameConstants* frame, float3 origin, float3 direction, float distance, uint entity)
{
    // Without VK_GEOMETRY_NO_DUPLICATE_ANY_HIT_INVOCATION_BIT a triangle may come up twice.
    static const uint kRemembered = 16;
    uint2 seen[kRemembered] = {};
    uint count = 0;
    float3 entered = float3(1.0);
    float3 left = float3(1.0);
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = distance;
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> query;
    // Trace by device address: Intel Windows driver 32.0.101.9261 misses non-zero AS descriptor
    // slots (#231).
    query.TraceRayInline(RaytracingAccelerationStructure(frame.tlas), RAY_FLAG_NONE,
                         kRayMaskAll, ray);
    while (query.Proceed())
    {
        if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            continue;
        }
        uint2 id = uint2(tracedInstance(frame, query.CandidateInstanceID(), query.CandidateGeometryIndex()), query.CandidatePrimitiveIndex());
        InstanceRecord instance = frame.instances[id.x];
        if ((instance.flags & kInstanceLightProxy) != 0 || instance.entity == entity)
        {
            continue;
        }
        MaterialRecord material = frame.materials[instance.material];
        if ((material.flags & kMaterialAlphaModeMask) == kAlphaModeMask &&
            !cutoutCovered(frame, id.x, id.y, query.CandidateTriangleBarycentrics(), 0.0))
        {
            continue;
        }
        bool repeated = false;
        for (uint i = 0; i < min(count, kRemembered); ++i)
        {
            repeated = repeated || all(seen[i] == id);
        }
        if (repeated)
        {
            continue;
        }
        if (count < kRemembered)
        {
            seen[count++] = id;
        }
        float3 amplitude = acousticMaterial(material).transmission;
        float3 energy = amplitude * amplitude;
        bool sheet = (material.flags & kMaterialDoubleSided) != 0;
        bool front = query.CandidateTriangleFrontFace();
        entered *= sheet || front ? energy : float3(1.0);
        left *= sheet || !front ? energy : float3(1.0);
        if (all(min(entered, left) < kInaudible))
        {
            query.Abort();
            return float3(0.0);
        }
    }
    return min(entered, left);
}

// The points are the same every frame, so that nothing flickers: the source's centre, then a sphere
// around it, without the points that a wall or door cuts off from the centre.
[shader("compute")]
[numthreads(8, 1, 1)]
void directMain(uint thread : SV_DispatchThreadID)
{
    uint index = thread / kAcousticPoints;
    uint point = thread % kAcousticPoints;
    if (index >= gAcoustics.sourceCount)
    {
        return;
    }
    FrameConstants* frame = gAcoustics.frame;
    AcousticSource source = gAcoustics.sources[index];
    AcousticSample result;
    result.energy = float3(0.0);
    result.tag = 1;
    float3 target = source.position;
    if (point > 0)
    {
        float2 u = float2((float(point) - 0.5) / float(kAcousticPoints - 1), frac(float(point) * kGoldenRatio));
        float3 direction = sphereDirection(u);
        bool inside = length(source.position) <= source.radius;
        if (inside || any(passedEnergy(frame, source.position, direction, source.radius, source.entity) < 1.0))
        {
            result.tag = 0;
        }
        target += direction * source.radius;
    }
    if (result.tag != 0)
    {
        float distance = length(target);
        result.energy = distance > 0.0
                            ? passedEnergy(frame, float3(0.0), target / distance, distance, source.entity)
                            : float3(1.0);
    }
    gAcoustics.samples[thread] = result;
}

// Uniform over the sphere: the R2 sequence, so that the paths of successive frames fill it evenly.
AcousticPath startPath(uint number)
{
    AcousticPath path;
    path.origin = float3(0.0);
    path.travelled = 0.0;
    path.direction = sphereDirection(float2(number * uint2(3242174889u, 2447445414u)) / 4294967296.0);
    path.carried = float3(1.0);
    return path;
}

// Paths from the listener, uniform over the sphere. The energy that a source of amplitude 1 at its
// minimum distance m sends to the listener by way of a surface is (1 - absorption) m² cos / r² / pi
// per solid angle, so a path carries 4 (1 - absorption) m² cos / r².
//
// A hall returns sound for more than a hundred bounces. Tracing them in one go would take long for
// few rays, so a path goes on in the next frame, and ends by chance in proportion to what is
// absorbed.
[shader("compute")]
[numthreads(64, 1, 1)]
void pathsMain(uint thread : SV_DispatchThreadID)
{
    FrameConstants* frame = gAcoustics.frame;
    // Index gAcoustics.samples directly instead of through an offset pointer: Intel Windows
    // driver 32.0.101.9261 crashes compiling chained PhysicalStorageBuffer OpPtrAccessChain
    // (#231).
    uint sampleBase = kMaxAcousticSources * kAcousticPoints + thread * kAcousticBounces;
    Random random = Random(uint2(thread, 0), gAcoustics.seed, kRandomAcoustics);
    AcousticPath path = gAcoustics.paths[thread];
    path.origin -= gAcoustics.moved;
    bool ended = gAcoustics.restart != 0 || all(path.direction == 0.0);
    for (uint i = 0; i < kAcousticBounces; ++i)
    {
        AcousticSample result;
        result.energy = float3(0.0);
        result.tag = 0;
        if (ended)
        {
            path = startPath((gAcoustics.seed * kAcousticBounces + i) * kAcousticPaths + thread);
            result.tag = kAcousticStart;
        }
        RayDesc ray;
        ray.Origin = path.origin;
        ray.Direction = path.direction;
        ray.TMin = 0.0;
        ray.TMax = kAcousticBins * kAcousticBinSeconds * kSpeedOfSound;
        TraceHit hit;
        ended = !traceClosest(frame, ray, kRayMaskAll, 0.0, hit);
        if (ended)
        {
            gAcoustics.samples[sampleBase + i] = result;
            continue;
        }
        Surface s = hitSurface(frame, hit.instance, hit.primitive, hit.barycentrics, path.direction);
        path.travelled += hit.distance;
        if ((s.flags & kInstanceLightProxy) != 0)
        {
            path.origin = leaveSurface(s, -s.geometricNormal);
            gAcoustics.samples[sampleBase + i] = result;
            continue;
        }
        AcousticMaterial material = acousticMaterial(frame.materials[s.material]);
        path.carried *= 1.0 - material.absorption;
        path.origin = leaveSurface(s, s.geometricNormal);

        // Every source gets its share of each bounce, so the choice needs no random number.
        uint index = (thread + i + gAcoustics.seed) % gAcoustics.sourceCount;
        AcousticSource source = gAcoustics.sources[index];
        float3 toSource = source.position - path.origin;
        float distance = max(length(toSource), 1e-4);
        toSource /= distance;
        float cosine = dot(toSource, s.geometricNormal);
        float delay = (path.travelled + distance - length(source.position)) / kSpeedOfSound;
        uint bin = uint(max(delay, 0.0) / kAcousticBinSeconds);
        if (cosine > 0.0 && bin < kAcousticBins)
        {
            float nearest = max(distance, max(source.minDistance, kMinReflectionDistance));
            float arriving = 4.0 * float(gAcoustics.sourceCount) * cosine * source.minDistance *
                             source.minDistance / (nearest * nearest);
            result.energy = path.carried * arriving * exp(-kAirAbsorption * (path.travelled + distance)) *
                            passedEnergy(frame, path.origin, toSource, distance, source.entity);
            result.tag |= index | (bin << 8);
        }
        gAcoustics.samples[sampleBase + i] = result;

        float3 reflected = 1.0 - material.absorption;
        float survival = max(reflected.x, max(reflected.y, reflected.z));
        ended = bin >= kAcousticBins || random.next() >= survival;
        path.carried /= survival;
        path.direction = random.next() < material.scattering
                             ? sampleCosineHemisphere(s.geometricNormal, random.next2())
                             : reflect(path.direction, s.geometricNormal);
    }
    path.direction = ended ? float3(0.0) : path.direction;
    gAcoustics.paths[thread] = path;
}
