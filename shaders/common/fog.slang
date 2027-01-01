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

// The sum over the media at p of extinction times albedo times phase function; 1/(m sr). `margin` as in
// fogVolumeShare.
float3 fogScatteringCoefficient(FrameConstants* frame, float3 p, float margin, float cosTheta)
{
    float3 scattering = fogExtinctionAt(frame, p) * hgPhase(frame.fogG, cosTheta) * frame.fogAlbedo;
    for (uint i = 0; i < frame.fogVolumeCount; ++i)
    {
        FogVolumeRecord v = frame.fogVolumes[i];
        scattering += fogVolumeShare(v, p, margin) * hgPhase(v.g, cosTheta) * v.albedo;
    }
    return scattering;
}

// The albedo times the phase function of the mixture `medium` = fogMediumAt(p, margin), each medium
// with its own.
float3 fogScattering(FrameConstants* frame, FogMedium medium, float3 p, float margin, float cosTheta)
{
    if (frame.fogVolumeCount == 0)
    {
        return medium.albedo * hgPhase(medium.g, cosTheta);
    }
    return fogScatteringCoefficient(frame, p, margin, cosTheta) / medium.extinction;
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
    float alone = 0.0; // The flight in the last volume found, as if it held the only medium.
    uint media = frame.fogDensity > 0.0 ? 1 : 0;
    for (uint i = 0; i < frame.fogVolumeCount; ++i)
    {
        FogVolumeRecord v = frame.fogVolumes[i];
        float2 span;
        if (fogVolumeSpan(v, origin, direction, distance, span))
        {
            last = max(last, span.y);
            alone = min(span.x + exponentialFlight(fogVolumeExtinction(v, origin.y + direction.y * span.x),
                                                   v.heightFalloff * direction.y, depth),
                        span.y);
            ++media;
        }
    }
    if (media == 1 && last > 0.0)
    {
        return alone; // The search below would take most of the time of the rays through a room's own fog.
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
// kFroxelDepth slices along the view ray between the distances `range` (FrameConstants::fogRange), linear
// within ~kFroxelScale of the camera and exponential beyond. When it does not start at the camera, the
// first slice covers the way there, which has no fog.

static const float kFroxelScale = 1.0;
// Distance stand-in for sky pixels.
static const float kSkyDistance = 1e30;

// The start of slice `w`.
float froxelDistance(float2 range, float w)
{
    float first = range.x > 0.0 ? 1.0 : 0.0;
    if (w < first)
    {
        return range.x * w;
    }
    float begin = kFroxelScale + range.x;
    return begin * pow((kFroxelScale + range.y) / begin, (w - first) / (float(kFroxelDepth) - first)) - kFroxelScale;
}

// The inverse of froxelDistance.
float froxelSlice(float2 range, float distance)
{
    if (distance < range.x)
    {
        return distance / range.x;
    }
    float first = range.x > 0.0 ? 1.0 : 0.0;
    float begin = kFroxelScale + range.x;
    return first + (float(kFroxelDepth) - first) * log((kFroxelScale + distance) / begin) /
                       log((kFroxelScale + range.y) / begin);
}

// The froxel volumes lie on the unjittered screen grid (rays cameraRay(uv * extent - jitter)), so
// their history reprojects without the TAA jitter. A pixel at `uv` samples the unjittered point
// uv + jitter / extent (FrameConstants::jitter).
float2 froxelScreenUv(FrameConstants* frame, float2 uv)
{
    return uv + frame.jitter / float2(frame.extent);
}

// The volume at `uvw`, across the screen by a cubic B-spline: linear filtering shows the froxels' grid, as the
// eye finds the kinks between them in smooth fog.
float4 froxelBicubic(uint volume, SamplerState s, float3 uvw)
{
    Texture3D<float4> texture = gSampledTextures3D[NonUniformResourceIndex(volume)];
    float3 size;
    texture.GetDimensions(size.x, size.y, size.z);
    float2 x = uvw.xy * size.xy - 0.5;
    float2 f = frac(x);
    float2 base = x - f + 0.5;
    float2 g = 1.0 - f;
    float2 w0 = g * g * g / 6.0;
    float2 w1 = 2.0 / 3.0 - 0.5 * f * f * (2.0 - f);
    float2 w3 = f * f * f / 6.0;
    float2 w2 = 1.0 - w0 - w1 - w3;
    float2 low = (base - 1.0 + w1 / (w0 + w1)) / size.xy;
    float2 high = (base + 1.0 + w3 / (w2 + w3)) / size.xy;
    float2 share = w2 + w3;
    float4 top = lerp(texture.SampleLevel(s, float3(low.x, low.y, uvw.z), 0.0),
                      texture.SampleLevel(s, float3(high.x, low.y, uvw.z), 0.0), share.x);
    float4 bottom = lerp(texture.SampleLevel(s, float3(low.x, high.y, uvw.z), 0.0),
                         texture.SampleLevel(s, float3(high.x, high.y, uvw.z), 0.0), share.x);
    return lerp(top, bottom, share.y);
}

// Fog between the camera and a surface `distance` meters away along `direction` (kSkyDistance for
// the sky) at screen position `uv`: the radiance (nits) times the transmittance, plus the
// in-scattering. Texel s of fogScattering integrates to the end of slice s (w = s + 1); nearer
// than that the fog fades in from none. Beyond the grid the transmittance is the closed form and
// the in-scattering continues with the last slice's source. The transmittance in w.
float4 applyFroxelFog(FrameConstants* frame, float2 uv, float3 direction, float distance, float3 radiance)
{
    if ((frame.flags & kFrameFroxelFog) == 0)
    {
        return float4(radiance, 1.0);
    }
    float3 rayOrigin = cameraRayOrigin(frame, uv * float2(frame.extent));
    uv = froxelScreenUv(frame, uv);
    SamplerState s = gSamplers[NonUniformResourceIndex(frame.clampSampler)];
    float w = froxelSlice(frame.fogRange, min(distance, frame.fogRange.y));
    float4 fog = froxelBicubic(frame.fogScattering, s, float3(uv, (max(w, 1.0) - 0.5) / float(kFroxelDepth)));
    fog = lerp(float4(0.0, 0.0, 0.0, 1.0), fog, saturate(w));
    float3 inScattered = fog.rgb;
    float transmittance = fog.a;
    if (distance > frame.fogRange.y)
    {
        float3 end = rayOrigin + direction * frame.fogRange.y;
        float far = fogTransmittance(frame, end, direction, distance - frame.fogRange.y);
        float3 source = gSampledTextures3D[NonUniformResourceIndex(frame.fogSource)].SampleLevel(
            s, float3(uv, 1.0 - 0.5 / float(kFroxelDepth)), 0.0).rgb;
        inScattered += transmittance * source * (1.0 - far);
        transmittance *= far;
    }
    return float4(radiance * transmittance + inScattered / frame.exposure, transmittance);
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
    return clip.w > 0.0 && all(abs(clip.xy) <= clip.w) && distance >= 0.0 && distance <= frame.fogRange.y;
}

// The froxel volumes of a frame: their gSampledTextures3D slots, `source` kNoFogVolume without any, and the
// exposure and fogRange they were made with.
struct FroxelVolumes
{
    uint source;
    uint nee;
    uint indirect;
    float exposure;
    float2 range;
};

// The source (nits) at the camera-relative point q towards ray direction `u`: that of the froxel
// volumes, or outside them the radiance cache's fog cell. A point without a cell takes the volume's edge.
float3 sampleFogSource(FrameConstants* frame, FroxelVolumes volumes, float3 q, float3 u)
{
    float3 cell;
    if (!insideFroxels(frame, q) && fogCellToward(frame, q, u, false, cell))
    {
        return cell;
    }
    SamplerState s = gSamplers[NonUniformResourceIndex(frame.clampSampler)];
    float3 uvw = froxelUvw(frame, volumes.range, q);
    float3 camera = gSampledTextures3D[NonUniformResourceIndex(volumes.source)].SampleLevel(s, uvw, 0.0).rgb;
    float4 n = gSampledTextures3D[NonUniformResourceIndex(volumes.nee)].SampleLevel(s, uvw, 0.0);
    float4 i = gSampledTextures3D[NonUniformResourceIndex(volumes.indirect)].SampleLevel(s, uvw, 0.0);
    return fogSourceToward(fogMediumAt(frame, q, kFogSurfaceMargin).g, camera, n, i, u) / volumes.exposure;
}

// What fogAlongIn adds to the radiance from the far end, with the source of the froxels without the light in
// the shaft maps (common/light_shafts.slang), `soft`. Only that towards the camera is known; its lobe is taken
// from the indirect light, which most of it is.
float3 softFogAlong(FrameConstants* frame, uint soft, float3 origin, float3 direction, float distance,
                    float transmittance, float at, uint taps)
{
    SamplerState s = gSamplers[NonUniformResourceIndex(frame.clampSampler)];
    float3 source = float3(0.0);
    [loop]
    for (uint i = 0; i < taps; ++i)
    {
        float quantile = (float(i) + at) / float(taps);
        float flight = fogFlightQuantile(frame, origin, direction, distance, transmittance, quantile);
        float3 q = origin + direction * flight;
        float3 uvw = froxelUvw(frame, frame.fogRange, q);
        float g = fogMediumAt(frame, q, kFogSurfaceMargin).g;
        float4 bands = froxelBicubic(frame.fogSourceIndirect, s, uvw);
        float3 view = cameraRay(frame, uvw.xy * float2(frame.extent) - frame.jitter);
        float turn = fogRestToward(g, bands, direction) / max(fogRestToward(g, bands, view), 1e-6);
        source += froxelBicubic(soft, s, uvw).rgb * turn;
    }
    return source * ((1.0 - transmittance) / (float(taps) * frame.exposure));
}

// Coordinates of the camera-relative point q in a froxel volume over `range`, clamped to the grid; a point
// behind the camera maps to the screen edge on its side.
float3 froxelUvw(FrameConstants* frame, float2 range, float3 q)
{
    float4 clip = mul(frame.viewProjection, float4(q, 1.0));
    float2 ndc = clip.w > 0.0 ? clip.xy / clip.w : clip.xy * 1e6;
    float slice = froxelSlice(range, max(viewDistance(frame, q), 0.0));
    return saturate(float3(froxelScreenUv(frame, ndc * 0.5 + 0.5), slice / float(kFroxelDepth)));
}

// Radiance reaching `origin` from `distance` meters along `direction` (kSkyDistance: the sky) that
// left the far end as `radiance`: attenuated, plus the in-scattering of the froxel `volumes`. The
// in-scattering takes the mean source of `taps` points, the quantiles (i + at) / taps, `at` in [0, 1), of the
// free flights that end on the segment, with the phase function along it. A uniform `at` makes that
// unbiased; one tap at 0.5 always reads the middle of the in-scattering, which is free of noise but overlit a
// closed room with a light shaft by 2 %.
float3 fogAlongIn(FrameConstants* frame, FroxelVolumes volumes, float3 origin, float3 direction, float distance,
                  float3 radiance, float at, uint taps = 1)
{
    float transmittance = fogTransmittance(frame, origin, direction, distance);
    if (volumes.source == kNoFogVolume || transmittance >= 1.0)
    {
        return radiance * transmittance;
    }
    float3 source = float3(0.0);
    [loop]
    for (uint i = 0; i < taps; ++i)
    {
        float quantile = (float(i) + at) / float(taps);
        float flight = fogFlightQuantile(frame, origin, direction, distance, transmittance, quantile);
        source += sampleFogSource(frame, volumes, origin + direction * flight, direction);
    }
    return radiance * transmittance + source / float(taps) * (1.0 - transmittance);
}

// fogAlongIn with this frame's froxel volume when it is up.
float3 fogAlong(FrameConstants* frame, float3 origin, float3 direction, float distance, float3 radiance, float at,
                uint taps = 1)
{
    FroxelVolumes volumes = { (frame.flags & kFrameFroxelFog) != 0 ? frame.fogSource : kNoFogVolume,
                              frame.fogSourceDirection, frame.fogSourceIndirect, frame.exposure, frame.fogRange };
    return fogAlongIn(frame, volumes, origin, direction, distance, radiance, at, taps);
}

// fogAlong between two camera-relative points.
float3 fogBetween(FrameConstants* frame, float3 from, float3 to, float3 radiance, float at)
{
    float3 d = to - from;
    float distance = length(d);
    return distance > 0.0 ? fogAlong(frame, from, d / distance, distance, radiance, at) : radiance;
}
