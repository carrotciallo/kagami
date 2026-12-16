// SPDX-License-Identifier: Apache-2.0
// Exponential-height fog (docs/rendering.md §3.3, §4.5): grey extinction
// sigma(y) = fogDensity * exp(-fogHeightFalloff * y) at world height y = cameraHeight + p.y.
// Along origin + t * direction the optical depth has the closed form
// tau(t) = sigma(origin) * t * (1 - exp(-a)) / a with a = fogHeightFalloff * direction.y * t.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/bindless.slang";
import "common/color.slang";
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
    return frame.fogDensity > 0.0;
}

float fogExtinctionAt(FrameConstants* frame, float3 p)
{
    return frame.fogDensity * exp(-frame.fogHeightFalloff * (frame.cameraHeight + p.y));
}

float fogTransmittance(FrameConstants* frame, float3 origin, float3 direction, float distance)
{
    if (!fogActive(frame))
    {
        return 1.0;
    }
    float a = frame.fogHeightFalloff * direction.y * distance;
    return exp(-fogExtinctionAt(frame, origin) * distance * oneMinusExpRatio(a));
}

// Distance to the next scattering event for uniform u, by inverting tau(t) = -log(1 - u);
// kNoScatter when the path leaves the medium (thinning upwards, its total depth is finite).
float fogFreeFlight(FrameConstants* frame, float3 origin, float3 direction, float u)
{
    float sigma = fogExtinctionAt(frame, origin);
    if (sigma <= 0.0)
    {
        return kNoScatter;
    }
    float depth = -log(1.0 - u);
    float x = depth * frame.fogHeightFalloff * direction.y / sigma;
    return x >= 1.0 ? kNoScatter : depth / sigma * negLogOneMinusRatio(x);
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

// Unit direction from the camera to the camera-relative point q; zero at the camera itself.
float3 froxelView(float3 q)
{
    return q * rsqrt(max(dot(q, q), 1e-12));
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
        float far = fogTransmittance(frame, direction * kFroxelRange, direction, distance - kFroxelRange);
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

// Largest factor fogSourceToward scales the rest lobe by to meet the camera value. Without a cap
// the gallery fog room's rest overshoots (Temporal256 RMSE 5.93 against 5.67); 1.5 fails the M7
// gate (0.065).
static const float kFogRestMaxScale = 2.0;

// The fog source that leaves a froxel back along a ray of direction `u` (§4.5), from its source
// towards the camera `camera` along `view` and the luminance bands (xyz: band-1 vector b, w: band 0
// l0) of its NEE light `nee` and of its indirect light `indirect`: the NEE part takes its lobe
// towards u (fogNeeToward); the rest (indirect and multiple scattering) is the band-1 lobe
// l0 + g b.u of the phase function. Band 1 flattens a forward peak, so where the exact rest
// towards the camera exceeds the lobe's value along `view`, the lobe scales up towards it, by at
// most kFogRestMaxScale. The color is the camera source's. Feedback paths localize the peak.
float3 fogSourceToward(float g, float3 camera, float4 nee, float4 indirect, float3 view, float3 u, bool feedback)
{
    float l = luminance(camera);
    if (l <= 0.0)
    {
        return float3(0.0);
    }
    float rest = max(indirect.w + g * dot(indirect.xyz, u), 0.0);
    float atView = indirect.w + g * dot(indirect.xyz, view);
    float cameraRest = l - fogNeeToward(g, nee, view);
    if (atView > 0.0 && cameraRest > atView)
    {
        float scale = min(cameraRest / atView, kFogRestMaxScale);
        if (feedback)
        {
            // Repeated scattering and diffuse deposits spread the peak into every direction.
            // Taper just the excess by the squared normalized HG lobe around the view.
            float a = abs(g);
            float d = (1.0 - a) * (1.0 - a);
            float ratio = d / (d + 2.0 * a * max(1.0 - dot(view, u), 0.0));
            scale = lerp(1.0, scale, ratio * ratio * ratio);
        }
        rest *= scale;
    }
    return camera * ((rest + fogNeeToward(g, nee, u)) / l);
}

// The source of the froxel volumes `source`, `nee` and `indirect`
// at the camera-relative point q towards ray direction `u`.
float3 sampleFogSource(FrameConstants* frame, uint source, uint nee, uint indirect, float3 q, float3 u, bool training)
{
    SamplerState s = gSamplers[NonUniformResourceIndex(frame.fogSampler)];
    float3 uvw = froxelUvw(frame, q);
    float3 camera = gSampledTextures3D[NonUniformResourceIndex(source)].SampleLevel(s, uvw, 0.0).rgb;
    float4 n = gSampledTextures3D[NonUniformResourceIndex(nee)].SampleLevel(s, uvw, 0.0);
    float4 i = gSampledTextures3D[NonUniformResourceIndex(indirect)].SampleLevel(s, uvw, 0.0);
    return fogSourceToward(frame.fogG, camera, n, i, froxelView(q), u, training);
}

// Froxel volume coordinates of the camera-relative point q, clamped to the grid; a point behind
// the camera maps to the screen edge on its side.
float3 froxelUvw(FrameConstants* frame, float3 q)
{
    float4 clip = mul(frame.viewProjection, float4(q, 1.0));
    float2 ndc = clip.w > 0.0 ? clip.xy / clip.w : clip.xy * 1e6;
    return saturate(float3(froxelScreenUv(frame, ndc * 0.5 + 0.5), froxelSlice(length(q)) / float(kFroxelDepth)));
}

// Radiance reaching `origin` from `distance` meters along `direction` (kSkyDistance: the sky) that
// left the far end as `radiance`: attenuated, plus the in-scattering of the froxel volumes `source`
// (kNoFogVolume: none), `nee` and `indirect`, pre-exposed with
// `exposure`. The in-scattering takes the froxel source at the point that splits it in half, with
// the phase function along this segment (sampleFogSource).
float3 fogAlongIn(FrameConstants* frame, uint source, uint nee, uint indirect, float exposure, float3 origin,
                  float3 direction, float distance, float3 radiance, bool training)
{
    float transmittance = fogTransmittance(frame, origin, direction, distance);
    if (source == kNoFogVolume || transmittance >= 1.0)
    {
        return radiance * transmittance;
    }
    float middle = min(fogFreeFlight(frame, origin, direction, 0.5 * (1.0 - transmittance)), distance);
    float3 inScattered =
        sampleFogSource(frame, source, nee, indirect, origin + direction * middle, direction, training);
    return radiance * transmittance + inScattered * (1.0 - transmittance) / exposure;
}

// fogAlongIn with this frame's froxel volume when it is up.
float3 fogAlong(FrameConstants* frame, float3 origin, float3 direction, float distance, float3 radiance)
{
    uint source = (frame.flags & kFrameFroxelFog) != 0 ? frame.fogSource : kNoFogVolume;
    return fogAlongIn(frame, source, frame.fogSourceDirection, frame.fogSourceIndirect, frame.exposure, origin,
                      direction, distance, radiance, false);
}

// fogAlong between two camera-relative points.
float3 fogBetween(FrameConstants* frame, float3 from, float3 to, float3 radiance)
{
    float3 d = to - from;
    float distance = length(d);
    return distance > 0.0 ? fogAlong(frame, from, d / distance, distance, radiance) : radiance;
}
