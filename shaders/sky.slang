// SPDX-License-Identifier: Apache-2.0
// Physical-sky LUT passes (docs/rendering.md §4.4, Hillaire 2020): transmittance, multiple
// scattering, sky view, the sky importance map (§4.1) and the aerial-perspective froxels. Each
// LUT holds Rec.709 values per unit sun illuminance; consumers scale by SkyRecord::sunIlluminance
// and convert to Rec.2020 (common/atmosphere.slang).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/passes.slang";
import "kagami/shader_lib/scene.slang";
import "common/atmosphere.slang";
import "common/geometry.slang";
import "common/sampling.slang";

[[vk::push_constant]] ConstantBuffer<SkyParams> gParams;

static const uint kTransmittanceSteps = 256;
// Per axis: 1024 directions. The ground's horizon makes the sphere integral converge slowly;
// 8x8 underestimates Psi_ms at the ground by 3 %, 32x32 is within 0.3 % (the LUT is built once).
static const uint kMultiScatteringDirections = 32;
static const uint kMultiScatteringSteps = 32;
static const uint kSkyViewSteps = 64;
static const uint kAerialSubsteps = 4;

// Sunlit Lambertian ground at planet-relative `p` on the ground sphere, per unit sun
// illuminance. The cosine handles the planet's shadow: an occlusion test from a point on the
// sphere itself would flip with rounding.
float3 groundRadiance(SkyRecord* sky, float3 p, float3 sun)
{
    float r = length(p);
    float cosSun = dot(p, sun) / r;
    return cosSun > 0.0 ? transmittanceToTop(sky, r, cosSun) * (cosSun * kGroundAlbedo / kPi) : float3(0.0);
}

// Distance along `d` from `p` to where the ray leaves the atmosphere or meets the ground.
float marchLength(float3 p, float3 d, out bool ground)
{
    float g = raySphere(p, d, kGroundRadius);
    ground = g > 0.0;
    return ground ? g : max(raySphere(p, d, kTopRadius), 0.0);
}

struct Scattering
{
    float3 radiance;      // Rec.709, per unit sun illuminance.
    float3 transmittance;
};

// In-scattering along `d` from planet-relative `origin` over [0, tMax] km in `steps` quadratically
// distributed segments, each integrated analytically with the medium at its midpoint (Hillaire
// 2020 eq. 3 with the multiple-scattering term Psi_ms). `ground` adds the lit albedo plane where
// the ray ends on the planet.
Scattering integrateScattering(SkyRecord* sky, float3 origin, float3 d, float3 sun, float tMax, uint steps,
                               bool ground)
{
    Scattering s;
    s.radiance = float3(0.0);
    s.transmittance = float3(1.0);
    float cosTheta = dot(d, sun);
    float phaseR = rayleighPhase(cosTheta);
    float phaseM = miePhase(cosTheta);
    float previous = 0.0;
    for (uint i = 1; i <= steps; ++i)
    {
        float x = float(i) / float(steps);
        float t = tMax * x * x;
        float dt = t - previous;
        float3 p = origin + d * (0.5 * (previous + t));
        previous = t;
        float r = length(p);
        Medium m = sampleMedium(r);
        float3 sunT = sunTransmittanceAt(sky, p, sun);
        float3 ms = multipleScattering(sky, r, dot(p, sun) / r);
        float3 scattered = (m.rayleigh * phaseR + m.mie * phaseM) * sunT + (m.rayleigh + m.mie) * ms;
        float3 segmentT = exp(-m.extinction * dt);
        float3 integral = (scattered - scattered * segmentT) / max(m.extinction, 1e-12);
        s.radiance += s.transmittance * integral;
        s.transmittance *= segmentT;
    }
    if (ground)
    {
        s.radiance += s.transmittance * groundRadiance(sky, origin + d * tMax, sun);
    }
    return s;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void transmittanceMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(kSkyTransmittanceWidth, kSkyTransmittanceHeight)))
    {
        return;
    }
    float2 uv = (float2(id.xy) + 0.5) / float2(kSkyTransmittanceWidth, kSkyTransmittanceHeight);
    float r;
    float mu;
    transmittanceRMu(uv, r, mu);
    float3 p = float3(0.0, r, 0.0);
    float3 d = float3(sqrt(max(1.0 - mu * mu, 0.0)), mu, 0.0);
    float span = max(raySphere(p, d, kTopRadius), 0.0);
    float3 depth = float3(0.0);
    float dt = span / float(kTransmittanceSteps);
    for (uint i = 0; i < kTransmittanceSteps; ++i)
    {
        depth += sampleMedium(length(p + d * ((float(i) + 0.5) * dt))).extinction * dt;
    }
    gStorageTextures[gParams.target][id.xy] = float4(exp(-depth), 1.0);
}

// Psi_ms (Hillaire 2020 §5.5): second-order isotropic scattering L_2 and the transfer f_ms,
// averaged over the sphere of directions, then summed as the series L_2 / (1 - f_ms).
[shader("compute")]
[numthreads(8, 8, 1)]
void multiScatteringMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(kSkyMultiScatteringSize)))
    {
        return;
    }
    SkyRecord* sky = gParams.frame.sky;
    float2 uv = float2(id.xy) / float(kSkyMultiScatteringSize - 1);
    float muSun = uv.x * 2.0 - 1.0;
    float r = kGroundRadius + uv.y * (kTopRadius - kGroundRadius);
    r = clamp(r, kGroundRadius + 1e-3, kTopRadius - 1e-3);
    float3 p = float3(0.0, r, 0.0);
    float3 sun = float3(sqrt(max(1.0 - muSun * muSun, 0.0)), muSun, 0.0);
    float3 second = float3(0.0);
    float3 transfer = float3(0.0);
    const float isotropic = 1.0 / (4.0 * kPi);
    for (uint j = 0; j < kMultiScatteringDirections; ++j)
    {
        for (uint i = 0; i < kMultiScatteringDirections; ++i)
        {
            float2 u = (float2(i, j) + 0.5) / float(kMultiScatteringDirections);
            float cosTheta = 1.0 - 2.0 * u.y;
            float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
            float phi = 2.0 * kPi * u.x;
            float3 d = float3(sinTheta * cos(phi), cosTheta, sinTheta * sin(phi));
            bool ground;
            float tMax = marchLength(p, d, ground);
            float3 throughput = float3(1.0);
            float previous = 0.0;
            for (uint k = 1; k <= kMultiScatteringSteps; ++k)
            {
                float x = float(k) / float(kMultiScatteringSteps);
                float t = tMax * x * x;
                float dt = t - previous;
                float3 q = p + d * (0.5 * (previous + t));
                previous = t;
                Medium m = sampleMedium(length(q));
                float3 scattering = m.rayleigh + m.mie;
                float3 segment = exp(-m.extinction * dt);
                float3 weight = throughput * (1.0 - segment) / max(m.extinction, 1e-12);
                second += weight * scattering * isotropic * sunTransmittanceAt(sky, q, sun);
                transfer += weight * scattering;
                throughput *= segment;
            }
            if (ground)
            {
                second += throughput * groundRadiance(sky, p + d * tMax, sun);
            }
        }
    }
    const float count = float(kMultiScatteringDirections * kMultiScatteringDirections);
    second /= count;
    transfer *= isotropic * 4.0 * kPi / count; // Mean over directions.
    gStorageTextures[gParams.target][id.xy] = float4(second / (1.0 - transfer), 1.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void skyViewMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(kSkyViewWidth, kSkyViewHeight)))
    {
        return;
    }
    SkyRecord* sky = gParams.frame.sky;
    float2 uv = (float2(id.xy) + 0.5) / float2(kSkyViewWidth, kSkyViewHeight);
    float cosViewZenith;
    float cosLightView;
    skyViewParams(uv, sky.viewRadius, cosViewZenith, cosLightView);
    // Local frame: the sun's azimuth is +X.
    float3 sun = float3(length(sky.sunDirection.xz), sky.sunDirection.y, 0.0);
    float sinViewZenith = sqrt(max(1.0 - cosViewZenith * cosViewZenith, 0.0));
    float sinLightView = sqrt(max(1.0 - cosLightView * cosLightView, 0.0));
    float3 d = float3(sinViewZenith * cosLightView, cosViewZenith, sinViewZenith * sinLightView);
    float3 p = float3(0.0, sky.viewRadius, 0.0);
    bool ground;
    float tMax = marchLength(p, d, ground);
    Scattering s = integrateScattering(sky, p, d, sun, tMax, kSkyViewSteps, ground);
    gStorageTextures[gParams.target][id.xy] = float4(s.radiance, 1.0);
}

// Sky importance map (§4.4): luminance * sin(theta) of the sky view in uniform (phi, theta) over
// the upper hemisphere, plus its sum pyramid for hierarchical warping. One workgroup.
[shader("compute")]
[numthreads(256, 1, 1)]
void skyImportanceMain(uint3 id : SV_GroupThreadID)
{
    SkyRecord* sky = gParams.frame.sky;
    float* map = sky.importance;
    const uint texels = kSkyImportanceWidth * kSkyImportanceHeight;
    for (uint i = id.x; i < texels; i += 256)
    {
        uint x = i % kSkyImportanceWidth;
        uint y = i / kSkyImportanceWidth;
        float2 angles = skyImportanceAngles(float2(x, y) + 0.5);
        float3 radiance = skyViewRadiance(sky, sphericalDirection(angles), sky.sunDirection) * sky.sunIlluminance;
        map[i] = max(dot(radiance, kRec709Luminance), 0.0) * sin(angles.y);
    }
    AllMemoryBarrierWithGroupSync();
    uint source = 0;
    uint width = kSkyImportanceWidth;
    uint height = kSkyImportanceHeight;
    while (width > 1)
    {
        uint target = source + width * height;
        uint w = max(width / 2, 1u);
        uint h = max(height / 2, 1u);
        for (uint i = id.x; i < w * h; i += 256)
        {
            uint x = i % w;
            uint y = i / w;
            float sum = 0.0;
            for (uint dy = 0; dy < height / h; ++dy)
            {
                for (uint dx = 0; dx < width / w; ++dx)
                {
                    sum += map[source + (y * (height / h) + dy) * width + x * (width / w) + dx];
                }
            }
            map[target + i] = sum;
        }
        AllMemoryBarrierWithGroupSync();
        source = target;
        width = w;
        height = h;
    }
}

static const float kAerialShadowRange = 1000.0; // Metres: trace sun/sky occlusion inside scene range.

bool aerialOccluded(FrameConstants* frame, float3 origin, float3 direction, float maxDist)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.02;
    ray.TMax = maxDist;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
    query.TraceRayInline(RaytracingAccelerationStructure(frame.tlas), RAY_FLAG_NONE, kTlasMaskOpaque, ray);
    while (query.Proceed())
    {
    }
    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

float aerialMaxViewDistance(FrameConstants* frame, uint2 tile)
{
    float maxHit = 0.0;
    float2 tileScale = float2(frame.extent) / float2(kAerialPerspectiveSize);
    for (int i = 0; i < 4; ++i)
    {
        float2 p = (float2(tile) + 0.25 + 0.5 * float2(i & 1, i >> 1)) * tileScale;
        RayDesc ray;
        ray.Origin = cameraRayOrigin(frame, p);
        ray.Direction = cameraRay(frame, p);
        ray.TMin = 0.01;
        ray.TMax = kAerialShadowRange;
        RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
        query.TraceRayInline(RaytracingAccelerationStructure(frame.tlas), RAY_FLAG_NONE, kTlasMaskOpaque, ray);
        while (query.Proceed())
        {
        }
        float dist = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? query.CommittedRayT() : kAerialShadowRange;
        maxHit = max(maxHit, dist);
    }
    return maxHit;
}

// Aerial-perspective froxels (§4.4): 32x32 screen tiles by 32 slices along the view ray at
// distances D (s + 0.5)^3 / 32^3, with in-scattering and transmittance from the camera.
// Within scene range, direct sunlight and sky multiple-scattering are shadowed against the opaque
// TLAS so enclosed rooms do not collect unshadowed outdoor Rayleigh haze, while open outdoor views
// match the analytical atmosphere integral.
[shader("compute")]
[numthreads(8, 8, 1)]
void aerialPerspectiveMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(kAerialPerspectiveSize)))
    {
        return;
    }
    FrameConstants* frame = gParams.frame;
    SkyRecord* sky = frame.sky;
    float2 pixel = (float2(id.xy) + 0.5) / float(kAerialPerspectiveSize) * float2(frame.extent);
    float3 worldOrigin = cameraRayOrigin(frame, pixel);
    float3 d = cameraRay(frame, pixel);
    float3 p = float3(0.0, sky.viewRadius, 0.0);
    float3 sun = sky.sunDirection;
    float cosTheta = dot(d, sun);
    float phaseR = rayleighPhase(cosTheta);
    float phaseM = miePhase(cosTheta);
    bool hasTlas = frame.tlas != 0;
    float maxHit = hasTlas ? aerialMaxViewDistance(frame, id.xy) : kAerialShadowRange;
    float lastSunVis = hasTlas && sun.y > 0.0 ? (aerialOccluded(frame, worldOrigin, sun, kAerialShadowRange) ? 0.0 : 1.0)
                                              : (sun.y > 0.0 ? 1.0 : 0.0);
    float lastSkyVis = hasTlas ? (aerialOccluded(frame, worldOrigin, float3(0.0, 1.0, 0.0), kAerialShadowRange) ? 0.0 : 1.0)
                               : 1.0;
    float3 radiance = float3(0.0);
    float3 transmittance = float3(1.0);
    float previous = 0.0;
    for (uint slice = 0; slice < kAerialPerspectiveSize; ++slice)
    {
        float w = (float(slice) + 0.5) / float(kAerialPerspectiveSize);
        float end = sky.aerialDistance * w * w * w;
        float dt = (end - previous) / float(kAerialSubsteps);
        for (uint k = 0; k < kAerialSubsteps; ++k)
        {
            float tKm = previous + (float(k) + 0.5) * dt;
            float3 q = p + d * tKm;
            float r = length(q);
            Medium m = sampleMedium(r);
            float sunVis = lastSunVis;
            float skyVis = lastSkyVis;
            float tMeters = tKm * 1e3;
            if (hasTlas)
            {
                if (tMeters >= kAerialShadowRange && maxHit >= kAerialShadowRange)
                {
                    sunVis = sun.y > 0.0 ? 1.0 : 0.0;
                    skyVis = 1.0;
                }
                else if (tMeters < maxHit)
                {
                    float3 qWorld = worldOrigin + d * tMeters;
                    sunVis = sun.y > 0.0 && !aerialOccluded(frame, qWorld, sun, kAerialShadowRange) ? 1.0 : 0.0;
                    skyVis = !aerialOccluded(frame, qWorld, float3(0.0, 1.0, 0.0), kAerialShadowRange) ? 1.0 : 0.0;
                    lastSunVis = sunVis;
                    lastSkyVis = skyVis;
                }
            }
            float3 scattered = (m.rayleigh * phaseR + m.mie * phaseM) * sunTransmittanceAt(sky, q, sun) * sunVis +
                               (m.rayleigh + m.mie) * multipleScattering(sky, r, dot(q, sun) / r) * skyVis;
            float3 segment = exp(-m.extinction * dt);
            radiance += transmittance * (scattered - scattered * segment) / max(m.extinction, 1e-12);
            transmittance *= segment;
        }
        previous = end;
        uint3 texel = uint3(id.xy, slice);
        gStorageTextures3D[gParams.target][texel] = float4(radiance, 1.0);
        gStorageTextures3D[gParams.target2][texel] = float4(transmittance, 1.0);
    }
}
