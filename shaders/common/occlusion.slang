// SPDX-License-Identifier: Apache-2.0
// Two-phase occlusion culling (docs/geometry.md §4.2): the Hi-Z pyramid layout hiz.slang writes
// and the conservative bounds test instance_cull and the VisBuffer task shader share.
//
// Level 0 halves the depth extent, rounded up; each further level halves the previous one,
// rounded up, down to 1 x 1. Texel (x, y) of level m holds the minimum (farthest, Reverse-Z)
// depth of pixels [x, x + 1) << (m + 1) by [y, y + 1) << (m + 1), clamped to the depth extent.
// Levels are packed row-major from level 0.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";

uint2 hizLevelExtent(uint2 extent0, uint level)
{
    uint2 e = extent0;
    for (uint i = 0; i < level; ++i)
    {
        e = max((e + 1) / 2, uint2(1));
    }
    return e;
}

uint hizLevelOffset(uint2 extent0, uint level)
{
    uint offset = 0;
    uint2 e = extent0;
    for (uint i = 0; i < level; ++i)
    {
        offset += e.x * e.y;
        e = max((e + 1) / 2, uint2(1));
    }
    return offset;
}

// Whether the camera-relative sphere is hidden behind the phase-1 depth. Conservative: the
// sphere's world-axis bounding box is projected with this frame's (jittered) view-projection;
// a box that reaches the near plane is visible. The pixel rectangle selects the level where it
// spans at most 2 x 2 texels; the box is occluded when its nearest depth lies behind the
// farthest depth under those texels.
bool sphereOccluded(FrameConstants* frame, OcclusionParams occlusion, float3 center, float radius)
{
    float4 nearPlane = frame.frustumPlanes[4];
    float2 lo = float2(1e30);
    float2 hi = float2(-1e30);
    float nearest = 0.0;
    for (uint i = 0; i < 8; ++i)
    {
        float3 corner = center + radius * float3((i & 1u) != 0 ? 1.0 : -1.0, (i & 2u) != 0 ? 1.0 : -1.0,
                                                 (i & 4u) != 0 ? 1.0 : -1.0);
        if (dot(nearPlane.xyz, corner) + nearPlane.w <= 0.0)
        {
            return false;
        }
        float4 clip = mul(frame.viewProjection, float4(corner, 1.0));
        float3 ndc = clip.xyz / clip.w;
        lo = min(lo, ndc.xy);
        hi = max(hi, ndc.xy);
        nearest = max(nearest, ndc.z);
    }
    // A pixel whose center (p + 0.5, jitter included in viewProjection) lies inside the
    // rectangle has p in [floor(lo), floor(hi)].
    float2 extent = float2(frame.extent);
    int2 limit = int2(frame.extent) - 1;
    uint2 p0 = uint2(clamp(int2(floor((lo * 0.5 + 0.5) * extent)), int2(0), limit));
    uint2 p1 = uint2(clamp(int2(floor((hi * 0.5 + 0.5) * extent)), int2(0), limit));
    // At shift s the rectangle spans at most two texels once s reaches the highest bit in which
    // its corners differ; level m has shift m + 1.
    uint differ = (p0.x ^ p1.x) | (p0.y ^ p1.y);
    uint shift = differ == 0 ? 1 : max(firstbithigh(differ), 1u);
    uint level = min(shift - 1, occlusion.hizLevels - 1);
    shift = level + 1;
    uint2 size = hizLevelExtent(occlusion.hizExtent, level);
    float* texels = occlusion.hiz + hizLevelOffset(occlusion.hizExtent, level);
    uint2 t0 = min(p0 >> shift, size - 1);
    uint2 t1 = min(p1 >> shift, size - 1);
    float farthest = min(min(texels[t0.y * size.x + t0.x], texels[t0.y * size.x + t1.x]),
                         min(texels[t1.y * size.x + t0.x], texels[t1.y * size.x + t1.x]));
    return nearest < farthest;
}
