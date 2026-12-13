// SPDX-License-Identifier: Apache-2.0
// Output of the accumulated (Mean and Converge) radiance: surface pixels receive aerial
// perspective in atmosphere mode (docs/rendering.md §4.4; sky pixels already include it), and
// every pixel the froxel fog (§4.5). No filtering: both modes stay unbiased.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/atmosphere.slang";
import "common/fog.slang";
import "common/geometry.slang";

[[vk::push_constant]] ConstantBuffer<SpatialParams> gParams;

[shader("compute")]
[numthreads(8, 8, 1)]
void spatialMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    float4 center = gStorageTextures[gParams.history][id.xy];
    float distance = gStorageTextures[gParams.gbuffer.position][id.xy].w;
    float2 uv = (float2(id.xy) + 0.5) / float2(frame.extent);
    float3 direction = cameraRay(frame, float2(id.xy) + 0.5);
    if (distance == 0.0)
    {
        gStorageTextures[gParams.output][id.xy] =
            float4(applyFroxelFog(frame, uv, direction, kSkyDistance, center.rgb), 1.0);
        return;
    }
    float3 radiance = center.rgb;
    if ((frame.flags & kFrameAtmosphere) != 0)
    {
        radiance = applyAerialPerspective(frame.sky, uv, distance, radiance);
    }
    radiance = applyFroxelFog(frame, uv, direction, distance, radiance);
    gStorageTextures[gParams.output][id.xy] = float4(radiance, 1.0);
}
