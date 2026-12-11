// SPDX-License-Identifier: Apache-2.0
// Lays the translucent target (premultiplied exposed radiance, docs/rendering.md §9.1) over the
// opaque radiance target. A compute pass, because blending into Rgba32Float is not mandatory.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";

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
