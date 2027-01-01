// SPDX-License-Identifier: Apache-2.0
// 1/N mean of the scene radiance of a static view, per pixel and without reprojection
// (docs/rendering.md §3.3): of the reference path tracer's samples, or of the noisy frames that the
// network would get. The history restarts on scene, camera and light commits and on a mode switch.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/atmosphere.slang";

[[vk::push_constant]] ConstantBuffer<AccumulateParams> gParams;

[shader("compute")]
[numthreads(8, 8, 1)]
void accumulateMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    float3 radiance = gStorageTextures[gParams.radiance][id.xy].rgb;
    float4 history = gParams.reset == 0 ? gStorageTextures[gParams.historyIn][id.xy] : float4(0.0);
    float count = history.a + 1.0;
    float3 mean = history.rgb + (radiance - history.rgb) / count;
    gStorageTextures[gParams.historyOut][id.xy] = float4(mean, count);
    if (gParams.position != kNoSignal && (frame.flags & kFrameAtmosphere) != 0)
    {
        float distance = gStorageTextures[gParams.position][id.xy].w;
        if (distance > 0.0) // The sky includes it.
        {
            mean = applyAerialPerspective(frame.sky, (float2(id.xy) + 0.5) / float2(frame.extent), distance, mean).rgb;
        }
    }
    gStorageTextures[gParams.radiance][id.xy] = float4(mean, 1.0);
}
