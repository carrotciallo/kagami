// SPDX-License-Identifier: Apache-2.0
// Temporal accumulation (Mirror-0 stand-in for the engine denoiser, docs/prototype.md §6).
// Temporal and mean modes remodulate the demodulated diffuse and specular signals and add emission;
// converge mode takes the reference path tracer's complete sample from `reference`. Either is blended
// with the history. Temporal mode reprojects through the motion vectors and rejects history
// whose distance disagrees; converge and mean modes are unbiased 1/N means for static views and
// tests. History is reset on scene, camera and light commits.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";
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
    float distance = gStorageTextures[gParams.gbuffer.position][id.xy].w;
    float3 radiance;
    if (gParams.mode == kAccumulateConverge)
    {
        radiance = gStorageTextures[gParams.reference][id.xy].rgb;
    }
    else
    {
        SignalSlots s = gParams.signals;
        radiance = remodulate(s, id.xy, gStorageTextures[s.diffuse][id.xy].rgb,
                              gStorageTextures[s.specular][id.xy].rgb, frame.exposure);
    }

    float4 history = float4(0.0);
    if (gParams.reset == 0)
    {
        if (gParams.mode != kAccumulateTemporal)
        {
            history = gStorageTextures[gParams.historyIn][id.xy];
        }
        else
        {
            float2 previous = previousPixel(frame, id.xy, gStorageTextures[gParams.motion][id.xy].xy);
            if (all(previous >= 0.0) && all(previous < float2(frame.prevInternalExtent)))
            {
                uint2 p = uint2(previous);
                float previousDistance = gStorageTextures[gParams.distanceIn][p].x;
                bool bothEmpty = distance == 0.0 && previousDistance == 0.0;
                bool sameSurface = distance > 0.0 && abs(previousDistance - distance) < 0.05 * distance;
                if (bothEmpty || sameSurface)
                {
                    history = gStorageTextures[gParams.historyIn][p];
                    history.a = min(history.a, float(gParams.maxSamples - 1));
                }
            }
        }
    }
    float count = history.a + 1.0;
    float3 mean = history.rgb + (radiance - history.rgb) / count;
    gStorageTextures[gParams.historyOut][id.xy] = float4(mean, count);
    gStorageTextures[gParams.distanceOut][id.xy] = float4(distance, 0.0, 0.0, 0.0);
}
