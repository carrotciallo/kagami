// SPDX-License-Identifier: Apache-2.0
// Around a vendor's upscaler (docs/rendering.md §7.5):
//   inputs   what every one of them reads: pre-exposed colour, depth, motion with that of the sky
//   output   its result as scene radiance, or this frame's nearest samples if it did not run

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";

[[vk::push_constant]] ConstantBuffer<VendorUpscaleParams> gParams;

[shader("compute")]
[numthreads(8, 8, 1)]
void vendorInputsMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    if (gParams.color != 0) // Frame generation alone does not read it.
    {
        float3 color = min(gStorageTextures[gParams.radiance][id.xy].rgb * frame.exposure, float3(6e4));
        gStorageTextures[gParams.color][id.xy] = float4(color, 1.0);
    }

    float4 position = gStorageTextures[gParams.position][id.xy];
    float depth = 0.0;
    float2 motion = gStorageTextures[gParams.motion][id.xy].xy;
    if (position.w > 0.0)
    {
        float4 clip = mul(frame.viewProjection, float4(position.xyz, 1.0));
        depth = clip.z / clip.w;
        if (orthographic(frame)) // Vendor code expects the depth of a perspective view.
        {
            float zNear = -frame.frustumPlanes[4].w;
            depth = zNear / max(position.w, zNear);
        }
    }
    else
    {
        // The sky: reproject the view direction, a point at infinity.
        float2 raster = float2(id.xy) + 0.5;
        float4 clip = previousSkyClip(frame, raster);
        motion = clip.w > 0.0 ? (clip.xy / clip.w * 0.5 + 0.5) * float2(frame.extent) - (raster + frame.jitter)
                              : float2(-1e4);
    }
    gStorageTextures[gParams.depth][id.xy] = float4(depth);
    gStorageTextures[gParams.vendorMotion][id.xy] = float4(motion, 0.0, 0.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void vendorOutputMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.nativeExtent))
    {
        return;
    }
    float3 color;
    if (gParams.upscaled != 0)
    {
        color = gStorageTextures[gParams.result][id.xy].rgb;
    }
    else
    {
        float2 q = (float2(id.xy) + 0.5) * float2(frame.extent) / float2(frame.nativeExtent);
        int2 nearest = clamp(int2(floor(q - frame.jitter)), int2(0), int2(frame.extent) - 1);
        color = gStorageTextures[gParams.color][nearest].rgb;
    }
    gStorageTextures[gParams.output][id.xy] = float4(max(color, float3(0.0)) / frame.exposure, 1.0);
}
