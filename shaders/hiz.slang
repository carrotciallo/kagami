// SPDX-License-Identifier: Apache-2.0
// Hi-Z pyramid of the phase-1 depth (docs/geometry.md §4.2), layout in common/occlusion.slang.
// hiz_tiles: one workgroup per kHizTile x kHizTile level-0 texels writes levels 0 to 5 of its
// tile. hiz_top: one workgroup reduces level 5 (at most kHizTopTexels a side) to the rest.
// Each texel keeps the minimum depth, the farthest under Reverse-Z. Reads past an edge clamp to
// it, which leaves every in-range texel the exact minimum of its footprint.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/passes.slang";
import "common/occlusion.slang";

[[vk::push_constant]] ConstantBuffer<HizParams> gParams;

static const uint kTileLevels = 6;
static const uint kHalfTile = kHizTile / 2;

groupshared float gTile[kHalfTile * kHalfTile];

float depthAt(int2 pixel)
{
    int2 p = min(pixel, int2(gParams.extent) - 1);
    return gSampledTextures[NonUniformResourceIndex(gParams.depth)].Load(int3(p, 0)).r;
}

void store(uint level, uint2 texel, float value)
{
    uint2 size = hizLevelExtent(gParams.hizExtent, level);
    if (all(texel < size))
    {
        gParams.hiz[hizLevelOffset(gParams.hizExtent, level) + texel.y * size.x + texel.x] = value;
    }
}

[shader("compute")]
[numthreads(kHalfTile, kHalfTile, 1)]
void hizTilesMain(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    // Levels 0 and 1: each thread reduces 4 x 4 pixels to 2 x 2 level-0 texels and one level-1
    // texel.
    uint2 level0 = group.xy * kHizTile + thread.xy * 2;
    float level1 = 1.0;
    for (uint i = 0; i < 4; ++i)
    {
        uint2 texel = level0 + uint2(i & 1u, i >> 1);
        int2 pixel = int2(texel * 2);
        float v = min(min(depthAt(pixel), depthAt(pixel + int2(1, 0))),
                      min(depthAt(pixel + int2(0, 1)), depthAt(pixel + int2(1, 1))));
        store(0, texel, v);
        level1 = min(level1, v);
    }
    store(1, group.xy * kHalfTile + thread.xy, level1);
    gTile[thread.y * kHalfTile + thread.x] = level1;

    // Levels 2 to 5 in groupshared memory, each compacted to its own row stride.
    for (uint level = 2; level < min(kTileLevels, gParams.hizLevels); ++level)
    {
        uint side = kHizTile >> level;
        GroupMemoryBarrierWithGroupSync();
        float v = 1.0;
        bool active = all(thread.xy < side);
        if (active)
        {
            uint2 s = thread.xy * 2;
            uint stride = side * 2;
            v = min(min(gTile[s.y * stride + s.x], gTile[s.y * stride + s.x + 1]),
                    min(gTile[(s.y + 1) * stride + s.x], gTile[(s.y + 1) * stride + s.x + 1]));
        }
        GroupMemoryBarrierWithGroupSync();
        if (active)
        {
            gTile[thread.y * side + thread.x] = v;
            store(level, group.xy * side + thread.xy, v);
        }
    }
}

static const uint kTopThreads = 256;

groupshared float gTop[kHizTopTexels * kHizTopTexels + (kHizTopTexels / 2) * (kHizTopTexels / 2)];

[shader("compute")]
[numthreads(kTopThreads, 1, 1)]
void hizTopMain(uint lane : SV_GroupIndex)
{
    uint2 size = hizLevelExtent(gParams.hizExtent, kTileLevels - 1);
    float* level5 = gParams.hiz + hizLevelOffset(gParams.hizExtent, kTileLevels - 1);
    for (uint i = lane; i < size.x * size.y; i += kTopThreads)
    {
        gTop[i] = level5[i];
    }
    // Ping-pong between the two halves of gTop.
    uint source = 0;
    uint target = kHizTopTexels * kHizTopTexels;
    for (uint level = kTileLevels; level < gParams.hizLevels; ++level)
    {
        GroupMemoryBarrierWithGroupSync();
        uint2 next = max((size + 1) / 2, uint2(1));
        for (uint i = lane; i < next.x * next.y; i += kTopThreads)
        {
            uint2 t = uint2(i % next.x, i / next.x) * 2;
            uint2 u = min(t + 1, size - 1);
            float v = min(min(gTop[source + t.y * size.x + t.x], gTop[source + t.y * size.x + u.x]),
                          min(gTop[source + u.y * size.x + t.x], gTop[source + u.y * size.x + u.x]));
            gTop[target + i] = v;
            store(level, uint2(i % next.x, i / next.x), v);
        }
        size = next;
        uint swap = source;
        source = target;
        target = swap;
    }
}
