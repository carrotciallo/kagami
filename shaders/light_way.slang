// SPDX-License-Identifier: Apache-2.0
// Accumulates where the light comes from (common/light_way.slang), from the lamp that lit each pixel and the rays of
// gi_trace. One thread per tile.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/light_samples.slang";
import "common/light_way.slang";
import "common/pixel_pick.slang";
import "common/random.slang";
import "common/sampling.slang";

[[vk::push_constant]] ConstantBuffer<LightWayParams> gParams;

static const float kLeastCosine = 0.15;  // Light from beside the surface counts as if it came at least as steeply.
static const float kMostOfUsual = 8.0;   // Times the light of earlier frames that one sample may bring.
static const float kMostWayFrames = 24.0;

// What arrives of `light`, as a white surface facing `normal` reflects it.
float4 arriving(float3 light, float3 way, float3 normal, float most)
{
    float y = min(luminance(light) * kPi / max(dot(way, normal), kLeastCosine), most);
    return float4(way * y, y);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void lightWayMain(uint3 id : SV_DispatchThreadID)
{
    LightWayParams p = gParams;
    FrameConstants* frame = p.frame;
    int2 tiles = int2((frame.extent + kLightWayTile - 1) / kLightWayTile);
    if (any(int2(id.xy) >= tiles))
    {
        return;
    }
    uint2 corner = id.xy * kLightWayTile;
    Random random = Random(id.xy, frame.frameIndex, kRandomLightWay);
    uint2 middle = min(corner + uint2(random.next2() * float(kLightWayTile)), frame.extent - 1);
    float distance = gStorageTextures[p.gbuffer.position][middle].w;
    if (distance <= 0.0)
    {
        gStorageTextures[p.wayOut][id.xy] = float4(0.0);
        gStorageTextures[p.wayOut][id.xy + uint2(tiles.x, 0)] = float4(0.0);
        return;
    }
    float frames = 0.0;
    float4 before = float4(0.0);
    if (p.wayValid != 0)
    {
        float2 previous = float2(middle) + 0.5 + gStorageTextures[p.motion][middle].xy;
        float2 at = previous / float2(frame.extent) * float2(frame.prevInternalExtent) / float(kLightWayTile);
        int2 tilesBefore = int2((frame.prevInternalExtent + kLightWayTile - 1) / kLightWayTile);
        before = lightWayAt(p.wayIn, tilesBefore, at, distance, 2, frames);
    }
    float most = frames >= 4.0 ? kMostOfUsual * before.w : 6e4;
    float4 direct = float4(0.0);
    float pixels = 0.0;
    for (uint i = 0; i < kLightWayTile * kLightWayTile; ++i)
    {
        uint2 pixel = corner + uint2(i % kLightWayTile, i / kLightWayTile);
        if (any(pixel >= frame.extent))
        {
            continue;
        }
        float4 light = gStorageTextures[p.direct][pixel];
        float away = gStorageTextures[p.gbuffer.position][pixel].w;
        bool metal = gStorageTextures[p.gbuffer.geometric][pixel].a > 0.5; // Reflects lamps, not their light.
        if (metal || away <= 0.0 || abs(away - distance) > kSameDistance * distance)
        {
            continue;
        }
        pixels += 1.0;
        if (light.a > 0.0)
        {
            direct += arriving(light.rgb, unpackWay(light.a), gStorageTextures[p.gbuffer.normal][pixel].xyz, most);
        }
    }
    float4 indirect = float4(0.0);
    float rays = 0.0;
    uint2 cells = lightBlocks(frame);
    uint blocks = kLightWayTile / frame.giBlock;
    for (uint i = 0; i < blocks * blocks; ++i)
    {
        uint2 cell = corner / frame.giBlock + uint2(i % blocks, i / blocks);
        if (any(cell >= cells))
        {
            continue;
        }
        BlockLight block = p.blockLights[cell.y * cells.x + cell.x];
        uint2 at = uint2(block.pixel & 0xFFFFu, block.pixel >> 16);
        if (block.pixel == kNoBlockLight ||
            abs(gStorageTextures[p.gbuffer.position][at].w - distance) > kSameDistance * distance)
        {
            continue;
        }
        rays += 1.0;
        indirect += arriving(block.light * frame.exposure, unpackOctahedral(block.way),
                             gStorageTextures[p.gbuffer.normal][at].xyz, most);
    }
    float4 now = direct / max(pixels, 1.0) + indirect / max(rays, 1.0);
    bool found = pixels + rays > 0.0;
    frames = found ? min(frames + 1.0, kMostWayFrames) : frames;
    float4 way = found ? lerp(before, now, 1.0 / frames) : before;
    if (!all(isfinite(way)))
    {
        way = float4(0.0);
        frames = 0.0;
    }
    gStorageTextures[p.wayOut][id.xy] = way;
    gStorageTextures[p.wayOut][id.xy + uint2(tiles.x, 0)] = float4(distance, frames, 0.0, 0.0);
}
