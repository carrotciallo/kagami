// SPDX-License-Identifier: Apache-2.0
// The environment of the frame, whichever its mode: a uniform radiance, the atmosphere of
// common/atmosphere.slang, or an equirectangular map (docs/rendering.md §4.4). Light selection
// calls the last two the sky.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/atmosphere.slang";
import "common/color.slang";
import "common/sampling.slang";

struct SkySample
{
    float3 direction;
    float pdf; // Solid angle, selection excluded.
};

// Image coordinates of the world direction `d`: +X is the center of an unrotated map and +Z is a
// quarter of its width to the right.
float2 environmentUv(FrameConstants* frame, float3 d)
{
    float u = 0.5 + (atan2(d.z, d.x) + frame.environmentRotation) / (2.0 * kPi);
    return float2(u - floor(u), atan2(length(d.xz), d.y) / kPi);
}

float3 environmentMapRadiance(FrameConstants* frame, float3 d)
{
    Texture2D<float4> image = gSampledTextures[NonUniformResourceIndex(frame.environmentMap)];
    uint width;
    uint height;
    image.GetDimensions(width, height);
    float2 uv = environmentUv(frame, d);
    // The sampler repeats: keep the zenith from filtering with the nadir.
    float border = 0.5 / float(height);
    uv.y = clamp(uv.y, border, 1.0 - border);
    SamplerState s = gSamplers[NonUniformResourceIndex(frame.linearSampler)];
    return frame.environment * rec709ToRec2020(image.SampleLevel(s, uv, 0.0).rgb);
}

// The table holds a texel per cell: the alias table's threshold and alias, and the solid-angle pdf
// of the cell.
static const uint2 kEnvironmentTableSize = uint2(kEnvironmentTableWidth, kEnvironmentTableHeight);

SkySample sampleEnvironmentMap(FrameConstants* frame, float2 u)
{
    Texture2D<float4> table = gSampledTextures[NonUniformResourceIndex(frame.environmentTable)];
    float2 scaled = u * float2(kEnvironmentTableSize);
    uint2 cell = min(uint2(scaled), kEnvironmentTableSize - 1);
    float2 f = saturate(scaled - float2(cell)); // Uniform in the cell; x also decides on the alias.
    float4 entry = table.Load(int3(int2(cell), 0));
    if (f.x < entry.x)
    {
        f.x /= entry.x;
    }
    else
    {
        f.x = (f.x - entry.x) / max(1.0 - entry.x, 1e-6);
        uint alias = uint(entry.y);
        cell = uint2(alias % kEnvironmentTableWidth, alias / kEnvironmentTableWidth);
        entry = table.Load(int3(int2(cell), 0));
    }
    // Uniform over the solid angle of the cell.
    float row = kPi / float(kEnvironmentTableHeight);
    float y = lerp(cos(float(cell.y) * row), cos(float(cell.y + 1) * row), f.y);
    float horizontal = sqrt(max(1.0 - y * y, 0.0));
    float phi =
        2.0 * kPi * ((float(cell.x) + f.x) / float(kEnvironmentTableWidth) - 0.5) - frame.environmentRotation;
    SkySample s;
    s.direction = float3(horizontal * cos(phi), y, horizontal * sin(phi));
    s.pdf = entry.z;
    return s;
}

float environmentMapPdf(FrameConstants* frame, float3 d)
{
    uint2 cell = min(uint2(environmentUv(frame, d) * float2(kEnvironmentTableSize)), kEnvironmentTableSize - 1);
    return gSampledTextures[NonUniformResourceIndex(frame.environmentTable)].Load(int3(int2(cell), 0)).z;
}

// Radiance (Rec.2020 nits) towards `d` without sun disks.
float3 environmentRadiance(FrameConstants* frame, float3 d)
{
    if (frame.environmentMap != 0)
    {
        return environmentMapRadiance(frame, d);
    }
    return (frame.flags & kFrameAtmosphere) != 0 ? atmosphereRadiance(frame.sky, d) : frame.environment;
}

// A direction towards the sky, for frames with a skyProbability.
SkySample sampleSky(FrameConstants* frame, float2 u)
{
    if (frame.environmentMap != 0)
    {
        return sampleEnvironmentMap(frame, u);
    }
    SkySample s;
    s.direction = sampleSkyDirection(frame.sky, u);
    s.pdf = skyDirectionPdf(frame.sky, s.direction);
    return s;
}

// Whether light sampling covers the environment towards `d`: the atmosphere's samples stop at the
// horizon (skyDirectionPdf), a map's do not.
bool skySampled(FrameConstants* frame, float3 d)
{
    return frame.skyProbability > 0.0 && (frame.environmentMap != 0 || d.y > 0.0);
}

// Solid-angle pdf with which light selection (common/emitters.slang) produces the sky direction
// `d` when it picks the sky with probability `selection`; 0 when the sky has no NEE.
float skyHitPdf(FrameConstants* frame, float selection, float3 d)
{
    if (selection <= 0.0)
    {
        return 0.0;
    }
    return selection * (frame.environmentMap != 0 ? environmentMapPdf(frame, d) : skyDirectionPdf(frame.sky, d));
}
