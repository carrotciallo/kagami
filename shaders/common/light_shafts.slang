// SPDX-License-Identifier: Apache-2.0
// Light shafts of directional lights and of their mirror images in local fog volumes (docs/rendering.md §4.5).
// shaftMapMain traces, per light, which points the light reaches: a grid of rays across the fog for the light
// itself, and one across the last mirror for each image. Each pixel then integrates the light along its view
// ray from these maps, without noise from rays and without the froxels' grid.

import "kagami/shader_lib/passes.slang";
import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/mirror_lights.slang";

// Steps along the view ray: their length in meters, and the most per light.
static const float kShaftStep = 0.15;
static const uint kShaftMaxSteps = 64;

// A light and the plane that its rays start on: the point at `uv` in [0, 1]^2 is origin + (uv.x * u + uv.y * v).
struct ShaftMap
{
    float3 origin;
    float3 u;
    float3 v;
    float3 normal;
    float3 direction; // Of the light.
    uint first;       // Texel of the light's map.
    uint size;        // Texels per edge.
    uint light;       // lights[] index
    uint mirrorLight; // or kNoMirrorLight.
};

// The lights with a map, the directional ones first.
uint shaftLights(FrameConstants* frame)
{
    return min(frame.directionalCount, kMaxShaftSuns);
}

uint shaftMaps(FrameConstants* frame)
{
    return shaftLights(frame) + frame.mirrorLightCount;
}

ShaftMap shaftMap(FrameConstants* frame, uint index)
{
    ShaftMap map;
    uint suns = shaftLights(frame);
    if (index >= suns)
    {
        uint image = index - suns;
        MirrorLight m = frame.mirrorLights[image];
        MirrorRecord mirror = frame.mirrors[m.mirrors[m.mirrorCount - 1]];
        float3 halfU = mirror.axisU / dot(mirror.axisU, mirror.axisU);
        float3 halfV = mirror.axisV / dot(mirror.axisV, mirror.axisV);
        map.origin = mirror.center - halfU - halfV;
        map.u = 2.0 * halfU;
        map.v = 2.0 * halfV;
        map.normal = mirror.normal;
        map.direction = m.direction;
        map.size = kShaftMirrorTexels;
        map.first = suns * kShaftSunTexels * kShaftSunTexels + image * kShaftMirrorTexels * kShaftMirrorTexels;
        map.light = m.light;
        map.mirrorLight = image;
        return map;
    }
    float3 direction = frame.lights[index].direction;
    float3 u = normalize(cross(abs(direction.y) < 0.9 ? float3(0, 1, 0) : float3(1, 0, 0), direction));
    float3 v = cross(direction, u);
    float3 low = float3(1e30);
    float3 high = float3(-1e30);
    for (uint i = 0; i < frame.fogVolumeCount; ++i)
    {
        float3 center = float3(0.0);
        float3 reach = float3(0.0);
        for (uint axis = 0; axis < 3; ++axis)
        {
            float4 row = frame.fogVolumes[i].rows[axis];
            float3 halfAxis = row.xyz / dot(row.xyz, row.xyz);
            center -= row.w * halfAxis;
            reach += abs(float3(dot(halfAxis, u), dot(halfAxis, v), dot(halfAxis, direction)));
        }
        float3 at = float3(dot(center, u), dot(center, v), dot(center, direction));
        low = min(low, at - reach);
        high = max(high, at + reach);
    }
    map.origin = low.x * u + low.y * v + low.z * direction;
    map.u = (high.x - low.x) * u;
    map.v = (high.y - low.y) * v;
    map.normal = direction;
    map.direction = direction;
    map.size = kShaftSunTexels;
    map.first = index * kShaftSunTexels * kShaftSunTexels;
    map.light = index;
    map.mirrorLight = kNoMirrorLight;
    return map;
}

// The share of the light that reaches the point `depth` past `uv` of the map, filtered over 2x2 texels.
float3 shaftVisibility(ShaftTexel* texels, ShaftMap map, float2 uv, float depth)
{
    float2 x = uv * float(map.size) - 0.5;
    int2 base = int2(floor(x));
    float2 f = x - float2(base);
    float3 sum = float3(0.0);
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        int2 corner = int2(i & 1u, i >> 1u);
        uint2 q = uint2(clamp(base + corner, int2(0), int2(map.size) - 1));
        ShaftTexel t = texels[map.first + q.y * map.size + q.x];
        if (depth < t.depth)
        {
            float2 w = lerp(1.0 - f, f, float2(corner));
            float3 light = unpackShaftLight(t.light);
            sum += w.x * w.y * (depth > t.glassDepth ? light * unpackShaftLight(t.tint) : light);
        }
    }
    return sum;
}

uint packShaftLight(float3 light)
{
    uint3 q = uint3(saturate(light) * float3(2047.0, 2047.0, 1023.0) + 0.5);
    return q.x | (q.y << 11) | (q.z << 22);
}

float3 unpackShaftLight(uint packed)
{
    return float3(float(packed & 2047u), float((packed >> 11) & 2047u), float(packed >> 22)) /
           float3(2047.0, 2047.0, 1023.0);
}

// The part of [span.x, span.y] where a + b t lies in [low, high].
float2 clipSpan(float2 span, float a, float b, float low, float high)
{
    if (abs(b) < 1e-9)
    {
        return a >= low && a <= high ? span : float2(1.0, 0.0);
    }
    float2 t = (float2(low, high) - a) / b;
    return float2(max(span.x, min(t.x, t.y)), min(span.y, max(t.x, t.y)));
}

// lightShafts' `offset` for a pixel: interleaved gradient noise, shifted per frame. The histories after it
// average the steps' offsets.
float shaftOffset(FrameConstants* frame, uint2 pixel)
{
    return frac(52.9829189 * frac(dot(float2(pixel), float2(0.06711056, 0.00583715))) +
                float(frame.frameIndex & 63u) * 0.61803399);
}

// The light (nits) that the fog between `origin` and `distance` meters along `direction` scatters towards the
// origin from the directional lights and their mirror images. `offset` in [0, 1) shifts the steps.
float3 lightShafts(FrameConstants* frame, ShaftTexel* texels, float3 origin, float3 direction, float distance,
                   float offset)
{
    float2 fog = float2(1e30, 0.0);
    for (uint i = 0; i < frame.fogVolumeCount; ++i)
    {
        float2 span;
        if (fogVolumeSpan(frame.fogVolumes[i], origin, direction, distance, span))
        {
            fog = float2(min(fog.x, span.x), max(fog.y, span.y));
        }
    }
    float3 sum = float3(0.0);
    if (fog.y <= fog.x)
    {
        return sum;
    }
    uint maps = shaftMaps(frame);
    [loop]
    for (uint i = 0; i < maps; ++i)
    {
        ShaftMap map = shaftMap(frame, i);
        // Along the view ray, the depth past the map's plane and the place on it are linear.
        float facing = 1.0 / dot(map.direction, map.normal);
        float depth0 = dot(origin - map.origin, map.normal) * facing;
        float depth1 = dot(direction, map.normal) * facing;
        float3 at0 = origin - map.origin - map.direction * depth0;
        float3 at1 = direction - map.direction * depth1;
        float2 inverse = float2(1.0 / dot(map.u, map.u), 1.0 / dot(map.v, map.v));
        float2 uv0 = float2(dot(at0, map.u), dot(at0, map.v)) * inverse;
        float2 uv1 = float2(dot(at1, map.u), dot(at1, map.v)) * inverse;
        float2 span = clipSpan(fog, depth0, depth1, 0.0, 1e30);
        span = clipSpan(span, uv0.x, uv1.x, 0.0, 1.0);
        span = clipSpan(span, uv0.y, uv1.y, 0.0, 1.0);
        if (span.y <= span.x)
        {
            continue;
        }
        LightRecord light = map.mirrorLight == kNoMirrorLight ? frame.lights[map.light]
                                                              : mirroredLight(frame, frame.mirrorLights[map.mirrorLight]);
        float3 value = sampleLight(light, origin, float2(0.5, 0.0)).value;
        float cosTheta = dot(direction, -map.direction);
        uint steps = clamp(uint(ceil((span.y - span.x) / kShaftStep)), 4u, kShaftMaxSteps);
        float step = (span.y - span.x) / float(steps);
        float3 scattered = float3(0.0);
        [loop]
        for (uint k = 0; k < steps; ++k)
        {
            float t = span.x + (float(k) + offset) * step;
            float depth = depth0 + depth1 * t;
            float3 visible = shaftVisibility(texels, map, uv0 + uv1 * t, depth);
            if (all(visible <= 0.0))
            {
                continue;
            }
            float3 p = origin + direction * t;
            FogMedium medium = fogMediumAt(frame, p, 0.0);
            if (medium.extinction <= 0.0)
            {
                continue;
            }
            float through = fogTransmittance(frame, origin, direction, t) *
                            fogTransmittance(frame, p, -map.direction, max(depth, 0.0));
            scattered += visible * fogScattering(frame, medium, p, 0.0, cosTheta) * (medium.extinction * through);
        }
        sum += scattered * value * step;
    }
    return sum;
}
