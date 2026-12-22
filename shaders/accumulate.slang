// SPDX-License-Identifier: Apache-2.0
// Accumulation of the lighting output when the denoiser does not run (docs/rendering.md §3.3).
// Mean mode remodulates the demodulated diffuse and specular signals and adds emission; converge
// mode takes the reference path tracer's complete sample from `reference`. Both are unbiased 1/N
// means of a static view, per pixel and without reprojection. History is reset on scene, camera
// and light commits and on a mode switch.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";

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
    float3 radiance;
    if (gParams.mode == kAccumulateConverge)
    {
        radiance = gStorageTextures[gParams.reference][id.xy].rgb;
    }
    else
    {
        SignalSlots s = gParams.signals;
        radiance = remodulate(s, id.xy, gStorageTextures[s.diffuse][id.xy].rgb,
                              gStorageTextures[s.specular][id.xy].rgb,
                              gStorageTextures[s.direct][id.xy].rgb, frame.exposure);
    }

    float4 history = gParams.reset == 0 ? gStorageTextures[gParams.historyIn][id.xy] : float4(0.0);
    float count = history.a + 1.0;
    float3 mean = history.rgb + (radiance - history.rgb) / count;
    gStorageTextures[gParams.historyOut][id.xy] = float4(mean, count);
}
