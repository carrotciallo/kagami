// SPDX-License-Identifier: Apache-2.0
// Outlines and the depth rim of toon surfaces (docs/rendering.md §4.6, RFC 0003 §3.6), found in the
// depth around a pixel. Both lie on the near surface, inside its silhouette, where the G-buffer
// holds what else a line needs: the material that colors it, its motion and its depth. Widths are in
// pixels of a 1080-line image, so that a line has the same share of the image at every resolution.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/geometry.slang";

// A surface that recedes by more than this per unit across the image is another one: the edge of a
// smooth shape, seen at less than 3 degrees, would otherwise be a line several pixels wide.
static const float kOutlineSlope = 20.0;
static const int kMaxOutlineRadius = 9; // toonRecord() limits the width.
// The rim appears where the surface behind is this much farther (meters), and is full at twice that.
static const float kRimGap = 0.1;

float linesToPixels(FrameConstants* frame, float lines)
{
    return lines * float(frame.extent.y) / 1080.0;
}

// Distance of the surface at `pixel` from the camera; far beyond any for the sky. Outside of the
// image nothing is known: 0, which is behind nothing and so makes no edge.
float surfaceDistance(FrameConstants* frame, uint position, int2 pixel)
{
    if (any(pixel < 0) || any(pixel >= int2(frame.extent)))
    {
        return 0.0;
    }
    float d = gStorageTextures[position][uint2(pixel)].w;
    return d > 0.0 ? d : 1e30;
}

// The distances around a workgroup of 8x8 pixels, as far as its widest outline needs them: a pixel
// reads some 40 of them, and its neighbors the same.
static const int kGroupSize = 8;
static const int kMaxWindow = kGroupSize + 2 * kMaxOutlineRadius;
groupshared float gDistances[kMaxWindow * kMaxWindow];
groupshared uint gOutlineRadius;
groupshared uint gFarthest; // Of the distances, as bits: positive floats sort like them.

uint outlineRadius(float width)
{
    return width > 0.0 ? min(uint(ceil(width)) + 1, uint(kMaxOutlineRadius)) : 0;
}

// Every invocation of the group calls this with the width of its outline in pixels, 0 for none.
void loadOutlineWindow(FrameConstants* frame, uint position, uint2 group, uint index, float width)
{
    if (index == 0)
    {
        gOutlineRadius = 0;
        gFarthest = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    InterlockedMax(gOutlineRadius, outlineRadius(width));
    GroupMemoryBarrierWithGroupSync();
    int radius = int(gOutlineRadius);
    int window = radius > 0 ? kGroupSize + 2 * radius : 0;
    float farthest = 0.0;
    for (int i = int(index); i < window * window; i += kGroupSize * kGroupSize)
    {
        int2 pixel = int2(group) * kGroupSize - radius + int2(i % window, i / window);
        gDistances[i] = surfaceDistance(frame, position, pixel);
        farthest = max(farthest, gDistances[i]);
    }
    InterlockedMax(gFarthest, asuint(farthest));
    GroupMemoryBarrierWithGroupSync();
}

// Share of the pixel that an outline `width` pixels wide covers. A sample whose nearest surface
// behind lies k pixels away is between k - 1 and k pixels from the edge, so summing the part of the
// line in that interval gives the line its width, also below one pixel. Jitter and TAAU turn the
// samples into an antialiased line.
float outlineCoverage(FrameConstants* frame, uint2 pixel, float width)
{
    if (width <= 0.0)
    {
        return 0.0;
    }
    int radius = int(outlineRadius(width));
    int window = kGroupSize + 2 * int(gOutlineRadius);
    int2 center = int2(pixel % uint(kGroupSize)) + int(gOutlineRadius);
    float distance = gDistances[center.y * window + center.x];
    float3 ray = cameraRay(frame, float2(pixel) + 0.5);
    float pixelSize = distance * length(cameraRay(frame, float2(pixel) + float2(0.5, 1.5)) - ray);
    if (asfloat(gFarthest) - distance <= kOutlineSlope * pixelSize)
    {
        return 0.0; // Most of a surface has no edge nearby.
    }
    float coverage = 0.0;
    uint behind = 0;
    uint total = 0;
    for (int y = -radius; y <= radius; ++y)
    {
        for (int x = -radius; x <= radius; ++x)
        {
            float away = length(float2(x, y));
            if (away == 0.0 || away > float(radius) + 0.5)
            {
                continue;
            }
            ++total;
            float gap = gDistances[(center.y + y) * window + center.x + x] - distance;
            if (gap > kOutlineSlope * pixelSize * away)
            {
                ++behind;
                coverage = max(coverage, saturate(width + 1.0 - away));
            }
        }
    }
    // At a straight edge at most half of the neighborhood lies behind. A strand not much wider than
    // its two lines has more: they fade, so that it keeps some of its color.
    return coverage * saturate(2.0 * (1.0 - float(behind) / float(total)));
}

// Share of the pixel that the rim covers: it lies within `lines` of an edge on the side of the light,
// and is narrower where the light comes from the camera or shines at it.
float depthRimCoverage(FrameConstants* frame, uint position, uint2 pixel, float lines, float3 v, float3 l)
{
    float width = linesToPixels(frame, lines);
    if (width <= 0.0)
    {
        return 0.0;
    }
    float4 surface = gStorageTextures[position][pixel];
    float4 at = mul(frame.viewProjection, float4(surface.xyz, 1.0));
    float4 change = mul(frame.viewProjection, float4(l, 0.0));
    float2 direction = (change.xy - at.xy / at.w * change.w) * float2(frame.extent);
    float2 target = float2(pixel) + direction / max(length(direction), 1e-6) * (width * length(cross(l, v)));
    int2 corner = int2(floor(target));
    float2 f = target - float2(corner);
    float rim = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        int2 tap = int2(i & 1, i >> 1);
        float2 weight = select(tap == 0, 1.0 - f, f);
        float gap = surfaceDistance(frame, position, corner + tap) - surface.w;
        rim += weight.x * weight.y * saturate(gap / kRimGap - 1.0);
    }
    return rim;
}
