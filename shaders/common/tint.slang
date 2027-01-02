// SPDX-License-Identifier: Apache-2.0
// The tint of a pixel (docs/rendering.md §7.5): what its surface makes of the light, which the network does not see.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";
import "common/light_way.slang";

static const float kLeastTint = 0.04;
static const float kBlendedTint = 0.5; // That of fog and of what blends over a surface, whose albedo nothing tells.

// Of the light around tile coordinates `at`, the share that the lobes of a surface get (facing()), within what the
// network can make up for where the light is known badly.
static const float kLeastFacing = 0.25;
static const float kMostFacing = 2.0;

// How the relief of a surface at `position` changes its light: x for the diffuse lobe, y for rough reflections. `uv`:
// its place in the image, `extent` that of the internal one.
float2 relief(FrameConstants* frame, uint slot, uint2 extent, float2 uv, float4 position, float3 normal)
{
    int2 tiles = int2((extent + kLightWayTile - 1) / kLightWayTile);
    WayState state;
    float4 way = lightWayAt(slot, tiles, uv * float2(extent) / float(kLightWayTile), position.w, 1, state);
    if (position.w <= 0.0 || way.w <= 0.0)
    {
        return float2(1.0);
    }
    float3 away = -directionToViewer(frame, position.xyz);
    float3 mean = normalize(state.normal);
    float2 f = float2(facing(way, normal) / facing(way, mean),
                      facing(way, reflect(away, normal)) / facing(way, reflect(away, mean)));
    return lerp(float2(1.0), clamp(f, kLeastFacing, kMostFacing), state.known);
}
