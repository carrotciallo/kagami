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
import "common/octahedral.slang";
import "common/pixel_pick.slang";
import "common/sampling.slang";

[[vk::push_constant]] ConstantBuffer<LightWayParams> gParams;

static const float kLeastCosine = 0.15;  // Light from beside the surface counts as if it came at least as steeply.
static const float kMostOfUsual = 8.0;   // Times the light of earlier frames that one sample may bring.
static const float kMostWayFrames = 32.0;
static const float kMostNormalFrames = 8.0;
// What a frame adds to WayState::known: lamps tell the direction at once, single rays from all around do not.
static const float kKnownByLamps = 0.34;
static const float kKnownByRays = 0.0625;
static const int kTilePixels = int(kLightWayTile * kLightWayTile);
static const int kKept = 8; // So many pixels of the surface of the previous frame, and the tile stays with it.

bool sameSurface(float a, float b)
{
    return a > 0.0 && abs(a - b) <= kSameDistance * b;
}

// What arrives of `light`, as a white surface facing `normal` reflects it.
float4 arriving(float3 light, float3 way, float3 normal, float most)
{
    float y = min(luminance(light) * kPi / max(dot(way, normal), kLeastCosine), most);
    return float4(way * y, y);
}

// The pixel of the tile at `corner`, by its index, whose surface the tile stands for: that of the previous frame, or
// the one with the most pixels. Drawn at random, tiles over thin things changed it all the time, and with it their
// relief.
int chosenPixel(LightWayParams p, uint2 corner)
{
    FrameConstants* frame = p.frame;
    float away[kTilePixels];
    for (int i = 0; i < kTilePixels; ++i)
    {
        uint2 pixel = min(corner + uint2(i % int(kLightWayTile), i / int(kLightWayTile)), frame.extent - 1);
        away[i] = gStorageTextures[p.gbuffer.position][pixel].w;
    }
    int chosen = -1;
    int most = 0;
    for (int k = p.wayValid != 0 ? -1 : 0; k < 8; ++k)
    {
        int candidate = k * 8 + (k * 5 + 2) % 8;
        float distance = 0.0;
        if (k < 0)
        {
            uint2 middle = min(corner + kLightWayTile / 2, frame.extent - 1);
            // From the middle of the tile: what moves the history moves it in every frame.
        float2 previous = float2(corner + kLightWayTile / 2) + gStorageTextures[p.motion][middle].xy;
            float2 at = previous / float2(frame.extent) * float2(frame.prevInternalExtent) / float(kLightWayTile);
            int2 tilesBefore = int2((frame.prevInternalExtent + kLightWayTile - 1) / kLightWayTile);
            int2 tile = clamp(int2(at), int2(0), tilesBefore - 1);
            distance = gSampledTextures[p.wayIn].Load(int3(tile + int2(tilesBefore.x, 0), 0)).x;
        }
        else
        {
            distance = away[candidate];
        }
        if (distance <= 0.0)
        {
            continue;
        }
        int count = 0;
        int first = -1;
        for (int i = 0; i < kTilePixels; ++i)
        {
            if (sameSurface(away[i], distance))
            {
                first = first < 0 ? i : first;
                ++count;
            }
        }
        if (k < 0 && count >= kKept)
        {
            return first;
        }
        if (k >= 0 && count > most)
        {
            most = count;
            chosen = candidate;
        }
    }
    return chosen;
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
    int chosen = chosenPixel(p, corner);
    uint2 inTile = uint2(max(chosen, 0) % int(kLightWayTile), max(chosen, 0) / int(kLightWayTile));
    uint2 pixel = min(corner + inTile, frame.extent - 1);
    float distance = chosen >= 0 ? gStorageTextures[p.gbuffer.position][pixel].w : 0.0;
    if (distance <= 0.0)
    {
        gStorageTextures[p.wayOut][id.xy] = float4(0.0);
        gStorageTextures[p.wayOut][id.xy + uint2(tiles.x, 0)] = float4(0.0);
        return;
    }
    WayState state = {};
    float4 before = float4(0.0);
    if (p.wayValid != 0)
    {
        // From the middle of the tile: what moves the history moves it in every frame.
        float2 previous = float2(corner + kLightWayTile / 2) + gStorageTextures[p.motion][pixel].xy;
        float2 at = previous / float2(frame.extent) * float2(frame.prevInternalExtent) / float(kLightWayTile);
        int2 tilesBefore = int2((frame.prevInternalExtent + kLightWayTile - 1) / kLightWayTile);
        before = lightWayAt(p.wayIn, tilesBefore, at, distance, 1, state);
        if (state.frames == 0.0)
        {
            before = lightWayAt(p.wayIn, tilesBefore, at, distance, 2, state);
        }
    }
    float most = state.frames >= 4.0 ? kMostOfUsual * before.w : 6e4;
    float4 direct = float4(0.0);
    float pixels = 0.0;
    float3 normals = float3(0.0);
    for (uint i = 0; i < kLightWayTile * kLightWayTile; ++i)
    {
        pixel = corner + uint2(i % kLightWayTile, i / kLightWayTile);
        if (any(pixel >= frame.extent))
        {
            continue;
        }
        float4 light = gStorageTextures[p.direct][pixel];
        float away = gStorageTextures[p.gbuffer.position][pixel].w;
        if (!sameSurface(away, distance))
        {
            continue;
        }
        float3 normal = gStorageTextures[p.gbuffer.normal][pixel].xyz;
        normals += normal;
        if (gStorageTextures[p.gbuffer.geometric][pixel].a > 0.5) // Metal reflects lamps, not their light.
        {
            continue;
        }
        pixels += 1.0;
        if (light.a > 0.0)
        {
            direct += arriving(light.rgb, unpackWay(light.a), normal, most);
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
            !sameSurface(gStorageTextures[p.gbuffer.position][at].w, distance))
        {
            continue;
        }
        rays += 1.0;
        indirect += arriving(block.light * frame.exposure, unpackOctahedral(block.way),
                             gStorageTextures[p.gbuffer.normal][at].xyz, most);
    }
    // Like the light, a mean over frames: of a rough surface the samples of each frame find another one.
    float3 mean = normalize(normals);
    float3 turned = lerp(state.normal, mean, 1.0 / (min(state.frames, kMostNormalFrames - 1.0) + 1.0));
    state.normal = state.frames >= 1.0 && dot(turned, turned) > 1e-4 ? turned : mean;
    float4 now = direct / max(pixels, 1.0) + indirect / max(rays, 1.0);
    bool found = pixels + rays > 0.0;
    float4 way = before;
    if (found)
    {
        state.frames = min(round(state.frames) + 1.0, kMostWayFrames);
        way = lerp(before, now, 1.0 / state.frames);
        float steady = (direct.w / max(pixels, 1.0)) / max(now.w, 1e-6);
        state.known = min(state.known + lerp(kKnownByRays, kKnownByLamps, steady), 1.0);
    }
    if (!all(isfinite(way)))
    {
        way = float4(0.0);
        state = {};
        state.normal = float3(0.0, 0.0, 1.0);
    }
    gStorageTextures[p.wayOut][id.xy] = way;
    gStorageTextures[p.wayOut][id.xy + uint2(tiles.x, 0)] = packWayTile(distance, state);
}
