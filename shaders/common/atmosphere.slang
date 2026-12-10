// SPDX-License-Identifier: Apache-2.0
// Physical atmosphere (docs/rendering.md §4.4): Hillaire 2020 with its Earth defaults. Lengths are
// in kilometers inside this module; positions are relative to the planet center, which sits
// SkyRecord::viewRadius below the camera-relative origin. Coefficients are defined at
// Rec.709-like wavelengths, so every LUT holds Rec.709 radiance per unit sun illuminance; only the
// output is scaled by the sun and converted to Rec.2020.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/sampling.slang";

static const float kGroundRadius = 6360.0;
static const float kTopRadius = 6460.0;
static const float3 kRayleighScattering = float3(5.802e-3, 13.558e-3, 33.1e-3); // per km
static const float kRayleighScaleHeight = 8.0;
static const float kMieScattering = 3.996e-3;
static const float kMieExtinction = 4.440e-3;
static const float kMieScaleHeight = 1.2;
static const float kMieG = 0.8;
static const float3 kOzoneAbsorption = float3(0.650e-3, 1.881e-3, 0.085e-3);
static const float kOzoneCenter = 25.0;
static const float kOzoneHalfWidth = 15.0;
static const float kGroundAlbedo = 0.3;

struct Medium
{
    float3 rayleigh;   // Scattering.
    float mie;         // Scattering.
    float3 extinction;
};

Medium sampleMedium(float radius)
{
    float h = max(radius - kGroundRadius, 0.0);
    float rayleighDensity = exp(-h / kRayleighScaleHeight);
    float mieDensity = exp(-h / kMieScaleHeight);
    float ozoneDensity = max(1.0 - abs(h - kOzoneCenter) / kOzoneHalfWidth, 0.0);
    Medium m;
    m.rayleigh = kRayleighScattering * rayleighDensity;
    m.mie = kMieScattering * mieDensity;
    m.extinction = m.rayleigh + kMieExtinction * mieDensity + kOzoneAbsorption * ozoneDensity;
    return m;
}

float rayleighPhase(float cosTheta)
{
    return 3.0 / (16.0 * kPi) * (1.0 + cosTheta * cosTheta);
}

// Cornette-Shanks.
float miePhase(float cosTheta)
{
    float g2 = kMieG * kMieG;
    float denom = 1.0 + g2 - 2.0 * kMieG * cosTheta;
    return 3.0 / (8.0 * kPi) * (1.0 - g2) * (1.0 + cosTheta * cosTheta) / ((2.0 + g2) * denom * sqrt(denom));
}

// Distance along the unit ray from `p` to the sphere of `radius` around the planet center
// (nearest positive root), or -1 on a miss.
float raySphere(float3 p, float3 d, float radius)
{
    float b = dot(p, d);
    float c = dot(p, p) - radius * radius;
    float disc = b * b - c;
    if (disc < 0.0)
    {
        return -1.0;
    }
    float s = sqrt(disc);
    float t0 = -b - s;
    float t1 = -b + s;
    return t0 > 0.0 ? t0 : (t1 > 0.0 ? t1 : -1.0);
}

// --- Transmittance LUT parametrization (Bruneton 2017) -----------------------------------------

float2 transmittanceUv(float r, float mu)
{
    float h = sqrt(kTopRadius * kTopRadius - kGroundRadius * kGroundRadius);
    float rho = sqrt(max(r * r - kGroundRadius * kGroundRadius, 0.0));
    float disc = r * r * (mu * mu - 1.0) + kTopRadius * kTopRadius;
    float d = max(-r * mu + sqrt(max(disc, 0.0)), 0.0);
    float dMin = kTopRadius - r;
    float dMax = rho + h;
    return float2((d - dMin) / (dMax - dMin), rho / h);
}

void transmittanceRMu(float2 uv, out float r, out float mu)
{
    float h = sqrt(kTopRadius * kTopRadius - kGroundRadius * kGroundRadius);
    float rho = h * uv.y;
    r = sqrt(rho * rho + kGroundRadius * kGroundRadius);
    float dMin = kTopRadius - r;
    float dMax = rho + h;
    float d = dMin + uv.x * (dMax - dMin);
    mu = d == 0.0 ? 1.0 : clamp((h * h - rho * rho - d * d) / (2.0 * r * d), -1.0, 1.0);
}

float3 transmittanceToTop(SkyRecord* sky, float r, float mu)
{
    return gSampledTextures[NonUniformResourceIndex(sky.transmittanceLut)]
        .SampleLevel(gSamplers[NonUniformResourceIndex(sky.sampler)], transmittanceUv(r, mu), 0.0)
        .rgb;
}

float3 multipleScattering(SkyRecord* sky, float r, float muSun)
{
    float2 uv = float2(0.5 + 0.5 * muSun, (r - kGroundRadius) / (kTopRadius - kGroundRadius));
    uv = (uv * float(kSkyMultiScatteringSize - 1) + 0.5) / float(kSkyMultiScatteringSize);
    return gSampledTextures[NonUniformResourceIndex(sky.multiScatteringLut)]
        .SampleLevel(gSamplers[NonUniformResourceIndex(sky.sampler)], uv, 0.0)
        .rgb;
}

// Transmittance from planet-relative `p` towards the sun, 0 in the planet's shadow.
float3 sunTransmittanceAt(SkyRecord* sky, float3 p, float3 sun)
{
    float r = length(p);
    float mu = dot(p, sun) / r;
    if (raySphere(p, sun, kGroundRadius) > 0.0)
    {
        return float3(0.0);
    }
    return transmittanceToTop(sky, r, mu);
}

// --- Sky-view LUT parametrization (Hillaire 2020 §5.3, non-linear in latitude) ------------------

// Texel-center mapping of a unit coordinate onto a LUT axis of `size` texels, and back.
float toSubUv(float u, uint size)
{
    return (u * float(size - 1) + 0.5) / float(size);
}

float fromSubUv(float u, uint size)
{
    return (u * float(size) - 0.5) / float(size - 1);
}

// Zenith angle of the horizon seen from `viewRadius`, and beta = pi - that angle.
float horizonZenith(float viewRadius, out float beta)
{
    float vHorizon = sqrt(max(viewRadius * viewRadius - kGroundRadius * kGroundRadius, 0.0));
    beta = acos(clamp(vHorizon / viewRadius, -1.0, 1.0));
    return kPi - beta;
}

float2 skyViewUv(float viewRadius, float cosViewZenith, float cosLightView, bool hitsGround)
{
    float beta;
    float zenithHorizon = horizonZenith(viewRadius, beta);
    float zenith = acos(clamp(cosViewZenith, -1.0, 1.0));
    float v = hitsGround ? 0.5 + 0.5 * sqrt(saturate((zenith - zenithHorizon) / beta))
                         : 0.5 * (1.0 - sqrt(saturate(1.0 - zenith / zenithHorizon)));
    float u = sqrt(saturate(0.5 - 0.5 * cosLightView));
    return float2(toSubUv(u, kSkyViewWidth), toSubUv(v, kSkyViewHeight));
}

void skyViewParams(float2 uv, float viewRadius, out float cosViewZenith, out float cosLightView)
{
    float u = fromSubUv(uv.x, kSkyViewWidth);
    float v = fromSubUv(uv.y, kSkyViewHeight);
    float beta;
    float zenithHorizon = horizonZenith(viewRadius, beta);
    if (v < 0.5)
    {
        float c = 1.0 - 2.0 * v;
        cosViewZenith = cos(zenithHorizon * (1.0 - c * c));
    }
    else
    {
        float c = 2.0 * v - 1.0;
        cosViewZenith = cos(zenithHorizon + beta * c * c);
    }
    cosLightView = 1.0 - 2.0 * u * u;
}

// Sky radiance (Rec.709, per unit sun illuminance) towards world direction `d` for a viewer at
// `viewRadius` with the sun towards `sun`, from the sky-view LUT. Excludes the sun disk.
float3 skyViewRadiance(SkyRecord* sky, float3 d, float3 sun)
{
    float2 horizontal = d.xz;
    float2 sunHorizontal = sun.xz;
    float lengths = length(horizontal) * length(sunHorizontal);
    float cosLightView = lengths > 1e-6 ? dot(horizontal, sunHorizontal) / lengths : 1.0;
    bool hitsGround = raySphere(float3(0.0, sky.viewRadius, 0.0), d, kGroundRadius) > 0.0;
    float2 uv = skyViewUv(sky.viewRadius, d.y, cosLightView, hitsGround);
    return gSampledTextures[NonUniformResourceIndex(sky.skyViewLut)]
        .SampleLevel(gSamplers[NonUniformResourceIndex(sky.sampler)], uv, 0.0)
        .rgb;
}

// --- Consumers ---------------------------------------------------------------------------------

static const float3 kRec709Luminance = float3(0.2126, 0.7152, 0.0722);

// (phi, theta) at continuous importance-map coordinates (texels; theta 0 at the zenith).
float2 skyImportanceAngles(float2 texel)
{
    return float2(texel.x * (2.0 * kPi / float(kSkyImportanceWidth)),
                  texel.y * (0.5 * kPi / float(kSkyImportanceHeight)));
}

float3 sphericalDirection(float2 angles)
{
    float sinTheta = sin(angles.y);
    return float3(sinTheta * cos(angles.x), cos(angles.y), sinTheta * sin(angles.x));
}

// Atmosphere sky radiance (Rec.2020 nits) towards `d`, without the sun disk.
float3 atmosphereRadiance(SkyRecord* sky, float3 d)
{
    return rec709ToRec2020(skyViewRadiance(sky, d, sky.sunDirection) * sky.sunIlluminance);
}

static const uint kSkyImportanceLevels = 8; // 128x64 down to 2x1, then the total.

uint skyImportanceOffset(uint level)
{
    uint offset = 0;
    for (uint i = 0; i < level; ++i)
    {
        offset += (kSkyImportanceWidth >> i) * (kSkyImportanceHeight >> i);
    }
    return offset;
}

// Solid-angle pdf of sampleSkyDirection for `d` (selection excluded); 0 below the horizon.
float skyDirectionPdf(SkyRecord* sky, float3 d)
{
    if (d.y <= 0.0)
    {
        return 0.0;
    }
    float theta = acos(saturate(d.y));
    float phi = atan2(d.z, d.x);
    phi = phi < 0.0 ? phi + 2.0 * kPi : phi;
    uint x = min(uint(phi / (2.0 * kPi) * float(kSkyImportanceWidth)), kSkyImportanceWidth - 1);
    uint y = min(uint(theta / (0.5 * kPi) * float(kSkyImportanceHeight)), kSkyImportanceHeight - 1);
    float total = sky.importance[skyImportanceOffset(kSkyImportanceLevels - 1)];
    float texelArea = (2.0 * kPi / float(kSkyImportanceWidth)) * (0.5 * kPi / float(kSkyImportanceHeight));
    float sinTheta = sin(theta);
    if (total <= 0.0 || sinTheta <= 0.0)
    {
        return 0.0;
    }
    return sky.importance[y * kSkyImportanceWidth + x] / (total * texelArea * sinTheta);
}

// Hierarchical warp through the sum pyramid: a direction distributed like the importance map.
float3 sampleSkyDirection(SkyRecord* sky, float2 u)
{
    uint level = kSkyImportanceLevels - 2; // 2x1.
    uint offset = skyImportanceOffset(level);
    float left = sky.importance[offset];
    float right = sky.importance[offset + 1];
    float p = left / max(left + right, 1e-30);
    uint2 texel = uint2(0, 0);
    if (u.x < p)
    {
        u.x /= p;
    }
    else
    {
        texel.x = 1;
        u.x = (u.x - p) / max(1.0 - p, 1e-30);
    }
    while (level > 0)
    {
        --level;
        offset = skyImportanceOffset(level);
        uint width = kSkyImportanceWidth >> level;
        uint2 c = texel * 2;
        float v00 = sky.importance[offset + c.y * width + c.x];
        float v10 = sky.importance[offset + c.y * width + c.x + 1];
        float v01 = sky.importance[offset + (c.y + 1) * width + c.x];
        float v11 = sky.importance[offset + (c.y + 1) * width + c.x + 1];
        float top = v00 + v10;
        float pTop = top / max(top + v01 + v11, 1e-30);
        float a = v00;
        float b = v10;
        if (u.y < pTop)
        {
            u.y /= pTop;
        }
        else
        {
            c.y += 1;
            u.y = (u.y - pTop) / max(1.0 - pTop, 1e-30);
            a = v01;
            b = v11;
        }
        float pLeft = a / max(a + b, 1e-30);
        if (u.x < pLeft)
        {
            u.x /= pLeft;
        }
        else
        {
            c.x += 1;
            u.x = (u.x - pLeft) / max(1.0 - pLeft, 1e-30);
        }
        texel = c;
    }
    return sphericalDirection(skyImportanceAngles(float2(texel) + saturate(u)));
}

// --- Frame environment ---------------------------------------------------------------------------

// Environment radiance (Rec.2020 nits) towards `d` without sun disks: the atmosphere, or the
// uniform environment.
float3 environmentRadiance(FrameConstants* frame, float3 d)
{
    return (frame.flags & kFrameAtmosphere) != 0 ? atmosphereRadiance(frame.sky, d) : frame.environment;
}

// Solid-angle pdf with which light selection (common/emitters.slang) produces the sky direction
// `d`, selection included; 0 when the sky has no NEE.
float skyHitPdf(FrameConstants* frame, float3 d)
{
    return frame.skyProbability > 0.0 ? frame.skyProbability * skyDirectionPdf(frame.sky, d) : 0.0;
}

// Aerial perspective (§4.4) between the camera and a surface `distance` meters away at screen
// position `uv`: the surface radiance times the transmittance, plus the in-scattered light.
// Froxel slice s ends at aerialDistance * ((s + 0.5) / N)^2, so sqrt(distance / aerialDistance)
// is the slice texture coordinate; nearer than the first slice end, the froxel fades out.
float3 applyAerialPerspective(SkyRecord* sky, float2 uv, float distance, float3 radiance)
{
    float w = sqrt(distance * 1e-3 / sky.aerialDistance);
    float first = 0.5 / float(kAerialPerspectiveSize);
    float fade = saturate(w / first);
    float3 uvw = float3(uv, max(w, first));
    SamplerState s = gSamplers[NonUniformResourceIndex(sky.sampler)];
    float3 scattering = gSampledTextures3D[NonUniformResourceIndex(sky.aerialScattering)].SampleLevel(s, uvw, 0.0).rgb;
    float3 transmittance =
        gSampledTextures3D[NonUniformResourceIndex(sky.aerialTransmittance)].SampleLevel(s, uvw, 0.0).rgb;
    transmittance = lerp(float3(1.0), transmittance, fade);
    scattering = rec709ToRec2020(scattering * sky.sunIlluminance) * fade;
    // Transmittance acts per Rec.709 channel, like the coefficients it comes from.
    float3 attenuated = rec709ToRec2020(transmittance * rec2020ToRec709(radiance));
    return attenuated + scattering;
}
