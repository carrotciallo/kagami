// SPDX-License-Identifier: Apache-2.0
// Light rays for one pixel of a block, 16 in most frames (docs/rendering.md §5.2). In each block of the frame the
// ray starts from one pixel, drawn in proportion to what it reflects, and every pixel then takes the light of one block
// around it. Were the light left to the pixels that found it, 16 times as strong, the network would keep the brightest
// as dots for many frames.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/fog.slang"; // kSkyDistance
import "common/geometry.slang";
import "common/random.slang";
import "common/signals.slang";

// Mean importance in a block from which on it always gets its ray; darker ones get theirs in fewer frames.
static const float kSureImportance = 0.15;
static const float kLeastChance = 0.25;

uint2 lightBlocks(FrameConstants* frame)
{
    return (frame.extent + frame.giBlock - 1) / frame.giBlock;
}

// The pixel of block `cell` whose ray stands for it in this frame; false for none.
bool pickPixel(FrameConstants* frame, SignalSlots signals, uint2 cell, uint stream, out uint2 pixel)
{
    pixel = cell * frame.giBlock;
    Random random = Random(cell, frame.frameIndex, stream);
    float sum = 0.0;
    float u = random.next(); // Uniform again after each choice, for the next one.
    for (uint i = 0; i < frame.giBlock * frame.giBlock; ++i)
    {
        uint2 p = cell * frame.giBlock + uint2(i % frame.giBlock, i / frame.giBlock);
        float w = all(p < frame.extent) ? luminance(indirectTint(signals, p)) : 0.0;
        if (!(w > 0.0))
        {
            continue; // Before the first light pixel it would use up `u`.
        }
        sum += w;
        u *= sum;
        if (u < w)
        {
            u /= w;
            pixel = p;
        }
        else
        {
            u = (u - w) / max(sum - w, 1e-30);
        }
    }
    float chance = clamp(sum / (kSureImportance * float(frame.giBlock * frame.giBlock)), kLeastChance, 1.0);
    return sum > 0.0 && random.next() < chance;
}

// Blocks to each side: nearer together, the network took the pixels of one light for detail.
static const float kGatherReach = 12.0;
// By the height of the image, where that is less: farther on the light differs. And what is always near enough.
static const float kGatherMost = 1.0 / 11.0;
static const float kGatherLeast = 1.0 / 90.0;
static const uint kGatherTries = 8;        // The last is the pixel's own block.
static const float kGatherPlane = 0.02;    // Off the plane of the pixel, by its distance: no longer the same surface.
static const float kGatherLikeness = 0.85; // Enough to take the light at once; else the likest of all has to do.

// The light of a block around `pixel`, as on a white surface: a random one, as a network takes light that neighbours
// share for detail. `open`: metres around the pixel without a wall that the light would pass through (nearestHit).
float3 gatherBlockLight(FrameConstants* frame, GBufferSlots gbuffer, BlockLight* lights, uint2 pixel, float open)
{
    float4 position = gStorageTextures[gbuffer.position][pixel];
    if (position.w <= 0.0)
    {
        return float3(0.0);
    }
    float3 normal = gStorageTextures[gbuffer.normal][pixel].xyz;
    float3 geometric = gStorageTextures[gbuffer.geometric][pixel].xyz;
    int2 cells = int2(lightBlocks(frame));
    int2 own = int2(pixel / frame.giBlock);
    // First by the pixel's place in its block, so that each light goes to as many pixels; at random where that fails.
    Random random = Random(pixel % frame.giBlock, frame.frameIndex, kRandomGiShare);
    float height = float(frame.extent.y);
    float far = min(kGatherReach * float(frame.giBlock), height * kGatherMost);
    float near = min(height * kGatherLeast, far);
    float size = pixelSizeAt(frame, float2(pixel) + 0.5, position.xyz);
    float pixels = clamp(0.5 * open / size, near, far);
    float least = near * size;
    int reach = max(int(pixels / float(frame.giBlock)), 1); // Blocks.
    float3 light = float3(0.0);
    float likest = -1e30;
    for (uint i = 0; i < kGatherTries && likest < kGatherLikeness; ++i)
    {
        if (i == 1)
        {
            random = Random(pixel, frame.frameIndex, kRandomGiShare);
        }
        int2 apart = int2(random.next2() * float(2 * reach + 1)) - reach;
        int2 cell = i + 1 < kGatherTries ? own + apart : own;
        if (any(cell < 0) || any(cell >= cells))
        {
            continue;
        }
        BlockLight block = lights[cell.y * cells.x + cell.x];
        if (block.pixel == kNoBlockLight)
        {
            continue;
        }
        uint2 at = uint2(block.pixel & 0xFFFFu, block.pixel >> 16);
        float3 way = gStorageTextures[gbuffer.position][at].xyz - position.xyz;
        float off = abs(dot(way, geometric)) / (kGatherPlane * position.w);
        float beyond = max(length(way) / max(open, least) - 1.0, 0.0);
        float likeness = dot(gStorageTextures[gbuffer.normal][at].xyz, normal) - off - beyond;
        if (likeness > likest)
        {
            likest = likeness;
            light = block.light;
        }
    }
    return light;
}

// The distance to the nearest surface that the rays of one block found, for the least of a group's.
float nearestHit(FrameConstants* frame, BlockLight* lights, int2 pixel)
{
    uint2 cells = lightBlocks(frame);
    uint2 cell = uint2(clamp(pixel, int2(0), int2(frame.extent) - 1)) / frame.giBlock;
    BlockLight block = lights[cell.y * cells.x + cell.x];
    return block.pixel == kNoBlockLight ? kSkyDistance : block.distance;
}
