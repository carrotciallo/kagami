// SPDX-License-Identifier: Apache-2.0
// Exponential-height fog (docs/rendering.md §3.3, §4.5): grey extinction
// sigma(y) = fogDensity * exp(-fogHeightFalloff * y) at world height y = cameraHeight + p.y.
// Along origin + t * direction the optical depth has the closed form
// tau(t) = sigma(origin) * t * (1 - exp(-a)) / a with a = fogHeightFalloff * direction.y * t.
// The local fog volumes (FrameConstants::fogVolumes) add media of the same form inside boxes and
// ellipsoids: a ray meets each over one span, so their optical depths stay closed forms and add up.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/bindless.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/radiance_cache.slang";
import "common/random.slang";
import "common/sampling.slang";

static const float kNoScatter = 3.0e38;

// (1 - exp(-x)) / x, with the series near 0 where the difference cancels.
float oneMinusExpRatio(float x)
{
    return abs(x) < 1e-2 ? 1.0 - x * (0.5 - x * (1.0 / 6.0 - x / 24.0)) : (1.0 - exp(-x)) / x;
}

// -log(1 - x) / x for x < 1, with the series near 0.
float negLogOneMinusRatio(float x)
{
    return abs(x) < 1e-2 ? 1.0 + x * (0.5 + x * (1.0 / 3.0 + x / 4.0)) : -log(1.0 - x) / x;
}

bool fogActive(FrameConstants* frame)
{
    return frame.fogDensity > 0.0 || frame.fogVolumeCount > 0;
}

// Extinction of the global medium at p; 1/m.
float fogExtinctionAt(FrameConstants* frame, float3 p)
{
    return frame.fogDensity > 0.0 ? frame.fogDensity * exp(-frame.fogHeightFalloff * (frame.cameraHeight + p.y)) : 0.0;
}

// Optical depth over `distance` meters of a medium of extinction `sigma` at the start that falls
// off with `slope` = height falloff * direction.y along the ray.
float exponentialDepth(float sigma, float slope, float distance)
{
    return sigma > 0.0 ? sigma * distance * oneMinusExpRatio(slope * distance) : 0.0;
}

// The distance at which exponentialDepth reaches `depth`; kNoScatter when it never does (thinning
// upwards, the total depth is finite).
float exponentialFlight(float sigma, float slope, float depth)
{
    if (sigma <= 0.0)
    {
        return kNoScatter;
    }
    float x = depth * slope / sigma;
    return x >= 1.0 ? kNoScatter : depth / sigma * negLogOneMinusRatio(x);
}

float3 fogVolumeLocal(FogVolumeRecord v, float4 q)
{
    return float3(dot(v.rows[0], q), dot(v.rows[1], q), dot(v.rows[2], q));
}

// The part of the segment from `origin` along `direction` inside the volume, as distances from
// `origin`; false when there is none.
bool fogVolumeSpan(FogVolumeRecord v, float3 origin, float3 direction, float distance, out float2 span)
{
    float3 o = fogVolumeLocal(v, float4(origin, 1.0));
    float3 d = fogVolumeLocal(v, float4(direction, 0.0));
    if (v.shape == kFogVolumeEllipsoid)
    {
        float a = dot(d, d);
        float middle = -dot(o, d) / a;
        float3 closest = o + d * middle;
        float halfSpan = sqrt(max(1.0 - dot(closest, closest), 0.0) / a);
        span = float2(middle - halfSpan, middle + halfSpan);
    }
    else
    {
        float3 inverse = 1.0 / select(abs(d) > 1e-12, d, float3(1e-12));
        float3 t0 = (-1.0 - o) * inverse;
        float3 t1 = (1.0 - o) * inverse;
        float3 enter = min(t0, t1);
        float3 leave = max(t0, t1);
        span = float2(max(max(enter.x, enter.y), enter.z), min(min(leave.x, leave.y), leave.z));
    }
    span = float2(max(span.x, 0.0), min(span.y, distance));
    return span.y > span.x;
}

// Extinction of a volume at the camera-relative height y, inside its shape; 1/m.
float fogVolumeExtinction(FogVolumeRecord v, float y)
{
    return v.density * exp(-v.heightFalloff * (y - v.centerY));
}

float fogOpticalDepth(FrameConstants* frame, float3 origin, float3 direction, float distance)
{
    float depth = exponentialDepth(fogExtinctionAt(frame, origin), frame.fogHeightFalloff * direction.y, distance);
    for (uint i = 0; i < frame.fogVolumeCount; ++i)
    {
        FogVolumeRecord v = frame.fogVolumes[i];
        float2 span;
        if (fogVolumeSpan(v, origin, direction, distance, span))
        {
            depth += exponentialDepth(fogVolumeExtinction(v, origin.y + direction.y * span.x),
                                      v.heightFalloff * direction.y, span.y - span.x);
        }
    }
    return depth;
}

float fogTransmittance(FrameConstants* frame, float3 origin, float3 direction, float distance)
{
    return fogActive(frame) ? exp(-fogOpticalDepth(frame, origin, direction, distance)) : 1.0;
}

// A scattering event: its distance (kNoScatter when the path leaves the fog) and the medium that
// scatters there.
struct FogEvent
{
    float distance;
    float3 albedo;
    float g;
};

// Samples the next scattering event. Overlapping media are independent, so each draws its own free
// flight and the nearest one scatters, which picks a medium by its share of the extinction there.
FogEvent sampleFogEvent(FrameConstants* frame, float3 origin, float3 direction, inout Random random)
{
    float depth = -log(1.0 - random.next());
    FogEvent event = { exponentialFlight(fogExtinctionAt(frame, origin), frame.fogHeightFalloff * direction.y, depth),
                       frame.fogAlbedo, frame.fogG };
    for (uint i = 0; i < frame.fogVolumeCount; ++i)
    {
        FogVolumeRecord v = frame.fogVolumes[i];
        float2 span;
        if (!fogVolumeSpan(v, origin, direction, event.distance, span))
        {
            continue;
        }
        float flight = span.x + exponentialFlight(fogVolumeExtinction(v, origin.y + direction.y * span.x),
                                                  v.heightFalloff * direction.y, -log(1.0 - random.next()));
        if (flight < span.y)
        {
            event = { flight, v.albedo, v.g };
        }
    }
    return event;
}

// The extinction that a volume adds to the mixture at p. One no farther than `margin` meters counts
// a little, so points just outside it take its albedo and asymmetry.
float fogVolumeShare(FogVolumeRecord v, float3 p, float margin)
{
    float3 q = abs(fogVolumeLocal(v, float4(p, 1.0)));
    float3 reach = 1.0 + margin * float3(length(v.rows[0].xyz), length(v.rows[1].xyz), length(v.rows[2].xyz));
    bool box = v.shape == kFogVolumeBox;
    if (box ? any(q > reach) : dot(q / reach, q / reach) > 1.0)
    {
        return 0.0;
    }
    bool inside = box ? all(q <= 1.0) : dot(q, q) <= 1.0;
    return inside ? fogVolumeExtinction(v, p.y) : 1e-4 * v.density;
}

// The media at a point as one: the mean albedo by extinction, the mean asymmetry by scattering.
struct FogMedium
{
    float extinction; // 0: no medium.
    float3 albedo;
    float g;
};

// The mixture at the camera-relative point p, with `margin` as in fogVolumeShare.
FogMedium fogMediumAt(FrameConstants* frame, float3 p, float margin)
{
    float extinction = fogExtinctionAt(frame, p);
    if (frame.fogVolumeCount == 0)
    {
        return { extinction, frame.fogAlbedo, frame.fogG };
    }
    float3 scattering = extinction * frame.fogAlbedo;
    float asymmetry = luminance(scattering) * frame.fogG;
    for (uint i = 0; i < frame.fogVolumeCount; ++i)
    {
        FogVolumeRecord v = frame.fogVolumes[i];
        float sigma = fogVolumeShare(v, p, margin);
        extinction += sigma;
        scattering += sigma * v.albedo;
        asymmetry += luminance(sigma * v.albedo) * v.g;
    }
    if (extinction <= 0.0)
    {
        return { 0.0, float3(0.0), 0.0 };
    }
    float weight = luminance(scattering);
    return { extinction, scattering / extinction, weight > 0.0 ? asymmetry / weight : 0.0 };
}

// The albedo times the phase function of the mixture `medium` = fogMediumAt(p, margin), each medium
// with its own.
float3 fogScattering(FrameConstants* frame, FogMedium medium, float3 p, float margin, float cosTheta)
{
    if (frame.fogVolumeCount == 0)
    {
        return medium.albedo * hgPhase(medium.g, cosTheta);
    }
    float3 scattering = fogExtinctionAt(frame, p) * hgPhase(frame.fogG, cosTheta) * frame.fogAlbedo;
    for (uint i = 0; i < frame.fogVolumeCount; ++i)
    {
        FogVolumeRecord v = frame.fogVolumes[i];
        scattering += fogVolumeShare(v, p, margin) * hgPhase(v.g, cosTheta) * v.albedo;
    }
    return scattering / medium.extinction;
}

// Rounding may put a point the free flight found on a volume's surface just outside it.
static const float kFogSurfaceMargin = 0.01;

// The quantile `at` in [0, 1) of the free flights that end within `distance`, for the segment's
// transmittance; in meters from `origin`.
float fogFlightQuantile(FrameConstants* frame, float3 origin, float3 direction, float distance, float transmittance,
                        float at)
{
    float depth = -log(1.0 - at * (1.0 - transmittance));
    float slope = frame.fogHeightFalloff * direction.y;
    float last = 0.0; // Where the segment leaves its last volume.
    for (uint i = 0; i < frame.fogVolumeCount; ++i)
    {
        float2 span;
        if (fogVolumeSpan(frame.fogVolumes[i], origin, direction, distance, span))
        {
            last = max(last, span.y);
        }
    }
    float before = last > 0.0 ? fogOpticalDepth(frame, origin, direction, last) : 0.0;
    if (before <= depth)
    {
        // Only the global medium is left.
        float sigma = fogExtinctionAt(frame, origin + direction * last);
        return min(last + exponentialFlight(sigma, slope, depth - before), distance);
    }
    float low = 0.0;
    float high = last;
    for (uint step = 0; step < 16; ++step)
    {
        float middle = 0.5 * (low + high);
        bool nearer = fogOpticalDepth(frame, origin, direction, middle) < depth;
        low = nearer ? middle : low;
        high = nearer ? high : middle;
    }
    return high;
}

// Henyey-Greenstein phase function of the angle between propagation directions; 1/sr.
float hgPhase(float g, float cosTheta)
{
    float denom = 1.0 + g * g - 2.0 * g * cosTheta;
    return (1.0 - g * g) / (4.0 * kPi * denom * sqrt(denom));
}

// A direction with pdf hgPhase(g, dot(direction, result)).
float3 sampleHg(float g, float3 direction, float2 u)
{
    float cosTheta;
    if (abs(g) < 1e-3)
    {
        cosTheta = 1.0 - 2.0 * u.x;
    }
    else
    {
        float s = (1.0 - g * g) / (1.0 - g + 2.0 * g * u.x);
        cosTheta = clamp((1.0 + g * g - s * s) / (2.0 * g), -1.0, 1.0);
    }
    float sinTheta = sqrt(max(0.0, 1.0 - cosTheta * cosTheta));
    float phi = 2.0 * kPi * u.y;
    float3 t;
    float3 b;
    basis(direction, t, b);
    return normalize(t * (sinTheta * cos(phi)) + b * (sinTheta * sin(phi)) + direction * cosTheta);
}

// --- Froxel volume (docs/rendering.md §4.5) ------------------------------------------------------
// kFroxelDepth slices along the view ray out to kFroxelRange meters, linear within ~kFroxelScale
// of the camera and exponential beyond: distance(w) = scale * ((1 + range / scale)^(w / N) - 1).

static const float kFroxelRange = 100.0;
static const float kFroxelScale = 1.0;
// Distance stand-in for sky pixels.
static const float kSkyDistance = 1e30;

float froxelDistance(float w)
{
    return kFroxelScale * (pow(1.0 + kFroxelRange / kFroxelScale, w / float(kFroxelDepth)) - 1.0);
}

float froxelSlice(float distance)
{
    return float(kFroxelDepth) * log(1.0 + distance / kFroxelScale) / log(1.0 + kFroxelRange / kFroxelScale);
}

// The froxel volumes lie on the unjittered screen grid (rays cameraRay(uv * extent - jitter)), so
// their history reprojects without the TAA jitter. A pixel at `uv` samples the unjittered point
// uv + jitter / extent (FrameConstants::jitter).
float2 froxelScreenUv(FrameConstants* frame, float2 uv)
{
    return uv + frame.jitter / float2(frame.extent);
}

// Fog between the camera and a surface `distance` meters away along `direction` (kSkyDistance for
// the sky) at screen position `uv`: the radiance (nits) times the transmittance, plus the
// in-scattering. Texel s of fogScattering integrates to the end of slice s (w = s + 1); nearer
// than that the fog fades in from none. Beyond the grid the transmittance is the closed form and
// the in-scattering continues with the last slice's source.
float3 applyFroxelFog(FrameConstants* frame, float2 uv, float3 direction, float distance, float3 radiance)
{
    if ((frame.flags & kFrameFroxelFog) == 0)
    {
        return radiance;
    }
    float3 rayOrigin = cameraRayOrigin(frame, uv * float2(frame.extent));
    uv = froxelScreenUv(frame, uv);
    SamplerState s = gSamplers[NonUniformResourceIndex(frame.fogSampler)];
    float w = froxelSlice(min(distance, kFroxelRange));
    float4 fog = gSampledTextures3D[NonUniformResourceIndex(frame.fogScattering)].SampleLevel(
        s, float3(uv, (max(w, 1.0) - 0.5) / float(kFroxelDepth)), 0.0);
    fog = lerp(float4(0.0, 0.0, 0.0, 1.0), fog, saturate(w));
    float3 inScattered = fog.rgb;
    float transmittance = fog.a;
    if (distance > kFroxelRange)
    {
        float3 end = rayOrigin + direction * kFroxelRange;
        float far = fogTransmittance(frame, end, direction, distance - kFroxelRange);
        float3 source = gSampledTextures3D[NonUniformResourceIndex(frame.fogSource)].SampleLevel(
            s, float3(uv, 1.0 - 0.5 / float(kFroxelDepth)), 0.0).rgb;
        inScattered += transmittance * source * (1.0 - far);
        transmittance *= far;
    }
    return radiance * transmittance + inScattered / frame.exposure;
}

// The NEE part of a froxel's luminance bands (xyz: band-1 vector b, w: band 0 l0) scattered
// back along a ray of direction `u`: an isotropic part plus a light from direction b with the
// share f = |b| / (3 l0) that has the same band 1, so a single directional light keeps its exact
// Henyey-Greenstein lobe.
float fogNeeToward(float g, float4 bands, float3 u)
{
    float length1 = length(bands.xyz);
    if (bands.w <= 0.0 || length1 <= 0.0)
    {
        return max(bands.w, 0.0);
    }
    float share = min(length1 / (3.0 * bands.w), 1.0);
    return bands.w * lerp(1.0, 4.0 * kPi * hgPhase(g, dot(u, bands.xyz) / length1), share);
}

// The rest of a froxel's luminance bands (xyz: band-1 vector b, w: band 0 l0), its indirect and
// multiply scattered light, scattered back along a ray of direction `u`. The light is read as a
// Henyey-Greenstein lobe around b with its own mean cosine |b| / (3 l0); the phase function
// convolves it to another such lobe whose asymmetry is the product of both. A forward peak keeps
// its higher bands that way, and nearly even light stays nearly even.
float fogRestToward(float g, float4 bands, float3 u)
{
    float length1 = length(bands.xyz);
    if (bands.w <= 0.0 || length1 <= 0.0)
    {
        return max(bands.w, 0.0);
    }
    float meanCosine = min(length1 / (3.0 * bands.w), 1.0);
    return bands.w * 4.0 * kPi * hgPhase(g * meanCosine, dot(u, bands.xyz) / length1);
}

// The fog source that leaves a froxel back along a ray of direction `u` (§4.5): the lobes of its
// NEE light `nee` and of its indirect light `indirect`, in the color of its source towards the
// camera `camera`.
float3 fogSourceToward(float g, float3 camera, float4 nee, float4 indirect, float3 u)
{
    float l = luminance(camera);
    return l > 0.0 ? camera * ((fogRestToward(g, indirect, u) + fogNeeToward(g, nee, u)) / l) : float3(0.0);
}

// Asks fogCellsMain to train the fog cell at `q`. The first request in a slot keeps it. The fog's own
// rays (`fogRay`) have one half of the slots: they run while fogCellsMain empties them, and would
// otherwise fill them all before the rays that light surfaces.
void requestFogCell(FrameConstants* frame, float3 q, bool fogRay)
{
    uint3 bits = asuint(q);
    uint slot = pcgHash(bits.x ^ pcgHash(bits.y ^ pcgHash(bits.z))) & (kFogRequests / 2 - 1);
    slot += fogRay ? kFogRequests / 2 : 0;
    if (frame.fogRequests[slot].stamp != 0)
    {
        return;
    }
    uint previous;
    InterlockedCompareExchange(frame.fogRequests[slot].stamp, 0u, kFogRequestBusy, previous);
    if (previous == 0)
    {
        frame.fogRequests[slot].position = q;
        DeviceMemoryBarrier(); // fogCellsMain may read the slot already.
        InterlockedExchange(frame.fogRequests[slot].stamp, frame.frameIndex + 1, previous);
    }
}

// The light (nits) that leaves the radiance cache's fog cell at `q` back along a ray of direction
// `u`, by the lobe of fogRestToward; false without a cell. Requests a sample for the cell.
bool fogCellToward(FrameConstants* frame, float3 q, float3 u, bool fogRay, out float3 radiance)
{
    requestFogCell(frame, q, fogRay);
    float4 bands;
    if (!cacheFogLookup(frame, q, radiance, bands))
    {
        return false;
    }
    radiance *= bands.w > 0.0 ? fogRestToward(fogMediumAt(frame, q, kFogSurfaceMargin).g, bands, u) / bands.w : 0.0;
    return true;
}

// Whether the froxel volume covers the camera-relative point q.
bool insideFroxels(FrameConstants* frame, float3 q)
{
    float4 clip = mul(frame.viewProjection, float4(q, 1.0));
    float distance = viewDistance(frame, q);
    return clip.w > 0.0 && all(abs(clip.xy) <= clip.w) && distance >= 0.0 && distance <= kFroxelRange;
}

// The source (nits) at the camera-relative point q towards ray direction `u`: that of the froxel
// volumes `source`, `nee` and `indirect`, pre-exposed with `exposure`, or outside them the radiance
// cache's fog cell. A point without a cell takes the volume's edge.
float3 sampleFogSource(FrameConstants* frame, uint source, uint nee, uint indirect, float exposure, float3 q, float3 u)
{
    float3 cell;
    if (!insideFroxels(frame, q) && fogCellToward(frame, q, u, false, cell))
    {
        return cell;
    }
    SamplerState s = gSamplers[NonUniformResourceIndex(frame.fogSampler)];
    float3 uvw = froxelUvw(frame, q);
    float3 camera = gSampledTextures3D[NonUniformResourceIndex(source)].SampleLevel(s, uvw, 0.0).rgb;
    float4 n = gSampledTextures3D[NonUniformResourceIndex(nee)].SampleLevel(s, uvw, 0.0);
    float4 i = gSampledTextures3D[NonUniformResourceIndex(indirect)].SampleLevel(s, uvw, 0.0);
    return fogSourceToward(fogMediumAt(frame, q, kFogSurfaceMargin).g, camera, n, i, u) / exposure;
}

// Froxel volume coordinates of the camera-relative point q, clamped to the grid; a point behind
// the camera maps to the screen edge on its side.
float3 froxelUvw(FrameConstants* frame, float3 q)
{
    float4 clip = mul(frame.viewProjection, float4(q, 1.0));
    float2 ndc = clip.w > 0.0 ? clip.xy / clip.w : clip.xy * 1e6;
    float slice = froxelSlice(max(viewDistance(frame, q), 0.0));
    return saturate(float3(froxelScreenUv(frame, ndc * 0.5 + 0.5), slice / float(kFroxelDepth)));
}

// Radiance reaching `origin` from `distance` meters along `direction` (kSkyDistance: the sky) that
// left the far end as `radiance`: attenuated, plus the in-scattering of the froxel volumes `source`
// (kNoFogVolume: none), `nee` and `indirect`, pre-exposed with `exposure`. The in-scattering takes
// the source at one point, the quantile `at` in [0, 1) of the free flights that end on the segment,
// with the phase function along it. A uniform `at` makes that unbiased; 0.5 always reads the middle
// of the in-scattering, which is free of noise but overlit a closed room with a light shaft by 2 %.
float3 fogAlongIn(FrameConstants* frame, uint source, uint nee, uint indirect, float exposure, float3 origin,
                  float3 direction, float distance, float3 radiance, float at)
{
    float transmittance = fogTransmittance(frame, origin, direction, distance);
    if (source == kNoFogVolume || transmittance >= 1.0)
    {
        return radiance * transmittance;
    }
    float flight = fogFlightQuantile(frame, origin, direction, distance, transmittance, at);
    float3 inScattered = sampleFogSource(frame, source, nee, indirect, exposure, origin + direction * flight, direction);
    return radiance * transmittance + inScattered * (1.0 - transmittance);
}

// fogAlongIn with this frame's froxel volume when it is up.
float3 fogAlong(FrameConstants* frame, float3 origin, float3 direction, float distance, float3 radiance, float at)
{
    uint source = (frame.flags & kFrameFroxelFog) != 0 ? frame.fogSource : kNoFogVolume;
    return fogAlongIn(frame, source, frame.fogSourceDirection, frame.fogSourceIndirect, frame.exposure, origin,
                      direction, distance, radiance, at);
}

// fogAlong between two camera-relative points.
float3 fogBetween(FrameConstants* frame, float3 from, float3 to, float3 radiance, float at)
{
    float3 d = to - from;
    float distance = length(d);
    return distance > 0.0 ? fogAlong(frame, from, d / distance, distance, radiance, at) : radiance;
}
