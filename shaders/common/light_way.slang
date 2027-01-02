// SPDX-License-Identifier: Apache-2.0
// Where the light comes from (docs/rendering.md §7.5): per tile of kLightWayTile squared pixels, over many frames, the
// luminance of the light that arrives, and the same times its direction. Against them the normal of a pixel tells how
// much of the light it gets, without noise: the relief of a surface, which a network takes for noise. So that a smooth
// surface has none, it is that of the pixel over that of the mean normal around it, which the tiles hold too.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";

// Directions in the alpha of SignalSlots::direct, which has 11 bits: a square of them, folded to an octahedron.
static const float kWaySide = 44.0;

float packWay(float3 d)
{
    float2 p = d.xy / (abs(d.x) + abs(d.y) + abs(d.z));
    if (d.z < 0.0)
    {
        p = (1.0 - abs(p.yx)) * select(p >= 0.0, float2(1.0), float2(-1.0));
    }
    float2 q = min(floor((p * 0.5 + 0.5) * kWaySide), kWaySide - 1.0);
    return 1.0 + q.x + kWaySide * q.y; // 0: none.
}

float3 unpackWay(float packed)
{
    float y = floor((packed - 1.0) / kWaySide);
    float2 q = float2(packed - 1.0 - kWaySide * y, y);
    float2 p = (q + 0.5) / kWaySide * 2.0 - 1.0;
    float3 d = float3(p, 1.0 - abs(p.x) - abs(p.y));
    float t = saturate(-d.z);
    d.xy += select(d.xy >= 0.0, float2(-t), float2(t));
    return normalize(d);
}

// The share of the light that a surface facing `n` gets, 1 on the average over all directions: linear bands, as
// Geomerics shape them ("Reconstructing Diffuse Lighting from Spherical Harmonic Data"), so that it never falls below 0.
float facing(float4 way, float3 n)
{
    float strength = length(way.xyz);
    if (!(strength > 0.0))
    {
        return 1.0;
    }
    float r = min(strength / way.w, 0.999);
    float q = 0.5 + 0.5 * dot(way.xyz / strength, n);
    float p = 1.0 + 2.0 * r;
    float a = (1.0 - r) / (1.0 + r);
    return a + (1.0 - a) * (p + 1.0) * pow(q, p);
}

static const float kSameDistance = 0.1; // Of tiles, by their distance to the camera.

struct WayState
{
    float frames;
    float known; // 0 to 1: noise in the direction would be worse than a surface without relief.
    float3 normal; // The mean of the surface.
};

// What a tile holds on the right: its distance to the camera, and the state.
float4 packWayTile(float distance, WayState state)
{
    float3 n = state.normal;
    float2 p = n.xy / max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6);
    p = n.z < 0.0 ? (1.0 - abs(p.yx)) * select(p >= 0.0, float2(1.0), float2(-1.0)) : p;
    return float4(distance, state.frames + 0.5 * state.known, p); // Whole frames.
}

WayState unpackWayTile(float4 tile)
{
    WayState state;
    state.frames = floor(tile.y);
    state.known = 2.0 * (tile.y - state.frames);
    float3 n = float3(tile.zw, 1.0 - abs(tile.z) - abs(tile.w));
    float t = saturate(-n.z);
    n.xy += select(n.xy >= 0.0, float2(-t), float2(t));
    state.normal = normalize(n);
    return state;
}

// The light ways around tile coordinates `at` in a texture that holds them on the left and distance and WayState on the
// right (shaders/light_way.slang). w: 0 if no tile there is as far from the camera.
float4 lightWayAt(uint slot, int2 tiles, float2 at, float distance, int reach, out WayState state)
{
    float2 base = floor(at - 0.5 * float(reach));
    float4 sum = float4(0.0);
    float weights = 0.0;
    state = {};
    for (int i = 0; i < (reach + 1) * (reach + 1); ++i)
    {
        int2 p = int2(base) + int2(i % (reach + 1), i / (reach + 1));
        float2 apart = 1.0 - abs(float2(p) + 0.5 - at) / (0.5 * float(reach + 1));
        if (any(p < 0) || any(p >= tiles) || any(apart <= 0.0))
        {
            continue;
        }
        float4 tile = gSampledTextures[slot].Load(int3(p + int2(tiles.x, 0), 0));
        float off = (tile.x - distance) / (kSameDistance * distance);
        float w = tile.y > 0.0 ? apart.x * apart.y * exp(-off * off) : 0.0;
        WayState there = unpackWayTile(tile);
        sum += w * gSampledTextures[slot].Load(int3(p, 0));
        state.frames += w * there.frames;
        state.known += w * there.known;
        state.normal += w * there.normal;
        weights += w;
    }
    float scale = weights > 1e-4 ? 1.0 / weights : 0.0;
    float confidence = smoothstep(0.02, 0.25, weights);
    state.frames *= scale;
    state.known *= scale * confidence;
    return sum * scale;
}
