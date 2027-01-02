// SPDX-License-Identifier: Apache-2.0
// Gives the pixels of glass that followed no path in this frame (common/glass_paths.slang followsGlass) what those
// beside them show (docs/rendering.md §9.2).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/glass_paths.slang";

[[vk::push_constant]] ConstantBuffer<TranslucentResolveParams> gParams;

static const float kSameImage = 12.0; // Pixels between what neighbours show of one image.
static const float kFilled = 0.1;     // What a filled pixel counts in the history of the tint: it is blurred.

[shader("compute")]
[numthreads(8, 8, 1)]
void glassFillMain(uint3 id : SV_DispatchThreadID)
{
    TranslucentResolveParams p = gParams;
    FrameConstants* frame = p.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent))
    {
        return;
    }
    uint instance = gStorageTexturesUint[p.visibility][pixel].x;
    if (instance == kInvalidInstance || followsGlass(frame, p.visibility, pixel))
    {
        return;
    }
    // Of the four, those that show the same as the first one, which is another in each frame.
    float4 place = float4(0.0);
    float4 through = float4(0.0);
    float4 light = float4(0.0);
    float4 guide = float4(0.0);
    float3 mirrored = float3(0.0);
    float4 first = float4(0.0);
    float count = 0.0;
    for (uint i = 0; i < 4; ++i)
    {
        uint2 from = besideGlass(frame, pixel, (i + frame.frameIndex) % 4);
        if (all(from == pixel) || gStorageTexturesUint[p.visibility][from].x != instance ||
            !followsGlass(frame, p.visibility, from))
        {
            continue;
        }
        float4 there = gStorageTextures[p.place][from];
        float4 gThere = gStorageTextures[p.guide][from];
        if (count == 0.0)
        {
            first = there;
        }
        else if ((first.x >= 0.0) != (there.x >= 0.0) || first.w != there.w ||
                 any(abs(first.xy - there.xy) > kSameImage) ||
                 dot(normalize(guide.xyz), gThere.xyz) < 0.92)
        {
            continue;
        }
        count += 1.0;
        place += there;
        through += gStorageTextures[p.through][from];
        light += gStorageTextures[p.translucent][from];
        guide += gThere;
        mirrored += gStorageTextures[p.mirrored][from].rgb;
    }
    if (count == 0.0) // Of another glass, for lack of its own.
    {
        uint2 from = uint2(pixel.x ^ 1, pixel.y);
        count = 1.0;
        place = gStorageTextures[p.place][from];
        through = gStorageTextures[p.through][from];
        light = gStorageTextures[p.translucent][from];
        guide = gStorageTextures[p.guide][from];
        mirrored = gStorageTextures[p.mirrored][from].rgb;
    }
    gStorageTextures[p.place][pixel] = place / count;
    gStorageTextures[p.through][pixel] = through / count;
    gStorageTextures[p.translucent][pixel] = light / count;
    gStorageTextures[p.guide][pixel] = float4(normalize(guide.xyz), guide.w / count);
    gStorageTextures[p.mirrored][pixel] = float4(mirrored / count, kFilled);
}
