// SPDX-License-Identifier: Apache-2.0
// Light rays for one pixel in 16, where a network denoises (docs/rendering.md §7.11). In each block of the frame the
// ray starts from one pixel, drawn in proportion to what it reflects, and every pixel then takes the light of one block
// around it. Were the light left to the pixels that found it, 16 times as strong, the network would keep the brightest
// as dots for many frames.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/random.slang";
import "common/signals.slang";

// Mean importance in a block from which on it always gets its ray; darker ones get theirs in fewer frames.
static const float kSureImportance = 0.15;
static const float kLeastChance = 0.25;

uint2 lightBlocks(FrameConstants* frame)
{
    return (frame.extent + kLightBlock - 1) / kLightBlock;
}

// The pixel of block `cell` whose ray stands for it in this frame; false for none.
bool pickPixel(FrameConstants* frame, SignalSlots signals, uint2 cell, uint stream, out uint2 pixel)
{
    pixel = cell * kLightBlock;
    Random random = Random(cell, frame.frameIndex, stream);
    float sum = 0.0;
    float u = random.next(); // Uniform again after each choice, for the next one.
    for (uint i = 0; i < kLightBlock * kLightBlock; ++i)
    {
        uint2 p = cell * kLightBlock + uint2(i % kLightBlock, i / kLightBlock);
        float w = all(p < frame.extent) ? luminance(pixelTint(signals, p)) : 0.0;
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
    float chance = clamp(sum / (kSureImportance * float(kLightBlock * kLightBlock)), kLeastChance, 1.0);
    return sum > 0.0 && random.next() < chance;
}

static const int kGatherReach = 6;         // Blocks to each side.
static const uint kGatherTries = 8;        // The last is the pixel's own block.
static const float kGatherPlane = 0.02;    // Off the plane of the pixel, by its distance: no longer the same surface.
static const float kGatherLikeness = 0.85; // Enough to take the light at once; else the likest of all has to do.

// The light of a block around `pixel`, as on a white surface: a random one, as a network takes light that neighbours
// share for detail.
float3 gatherBlockLight(FrameConstants* frame, GBufferSlots gbuffer, BlockLight* lights, uint2 pixel)
{
    float4 position = gStorageTextures[gbuffer.position][pixel];
    if (position.w <= 0.0)
    {
        return float3(0.0);
    }
    float3 normal = gStorageTextures[gbuffer.normal][pixel].xyz;
    float3 geometric = gStorageTextures[gbuffer.geometric][pixel].xyz;
    int2 cells = int2(lightBlocks(frame));
    int2 own = int2(pixel / kLightBlock);
    // First by the pixel's place in its block, so that each light goes to as many pixels; at random where that fails.
    Random random = Random(pixel % kLightBlock, frame.frameIndex, kRandomGiShare);
    float3 light = float3(0.0);
    float likest = -1e30;
    for (uint i = 0; i < kGatherTries && likest < kGatherLikeness; ++i)
    {
        if (i == 1)
        {
            random = Random(pixel, frame.frameIndex, kRandomGiShare);
        }
        int2 apart = int2(random.next2() * float(2 * kGatherReach + 1)) - kGatherReach;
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
        float off = abs(dot(gStorageTextures[gbuffer.position][at].xyz - position.xyz, geometric));
        float likeness = dot(gStorageTextures[gbuffer.normal][at].xyz, normal) - off / (kGatherPlane * position.w);
        if (likeness > likest)
        {
            likest = likeness;
            light = block.light;
        }
    }
    return light;
}
