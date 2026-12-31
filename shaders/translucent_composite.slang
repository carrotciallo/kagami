// SPDX-License-Identifier: Apache-2.0
// Lays the translucent target (premultiplied exposed radiance, docs/rendering.md §9.1) over the
// opaque radiance target. A compute pass, because blending into Rgba32Float is not mandatory.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<TranslucentCompositeParams> gParams;

[shader("compute")]
[numthreads(8, 8, 1)]
void compositeMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    float4 over = gStorageTextures[gParams.translucent][id.xy];
    if (over.a <= 0.0 && all(over.rgb == 0.0))
    {
        return;
    }
    float4 radiance = gStorageTextures[gParams.radiance][id.xy];
    gStorageTextures[gParams.radiance][id.xy] = float4(over.rgb / frame.exposure + (1.0 - over.a) * radiance.rgb, radiance.a);
}

[[vk::push_constant]] ConstantBuffer<GlassImageParams> gGlass;

// Adds what the glass shows of the opaque image, and its reflections, to its own light: translucent.slang traces the
// glass at the same time as the light of that image. A pass ahead of the composite, which changes the image.
[shader("compute")]
[numthreads(8, 8, 1)]
void glassImageMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gGlass.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent) || gStorageTexturesUint[gGlass.visibility][pixel].x == kInvalidInstance)
    {
        return;
    }
    float4 light = gStorageTextures[gGlass.translucent][pixel];
    light.rgb += gStorageTextures[gGlass.reflection][pixel].rgb;
    float2 place = gStorageTextures[gGlass.place][pixel].xy;
    if (place.x >= 0.0)
    {
        light.rgb += gStorageTextures[gGlass.through][pixel].rgb * gStorageTextures[gGlass.radiance][uint2(place)].rgb *
                     frame.exposure;
    }
    gStorageTextures[gGlass.translucent][pixel] = float4(min(light.rgb, float3(6e4)), 1.0);
}
