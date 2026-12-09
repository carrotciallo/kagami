// SPDX-License-Identifier: Apache-2.0
// Direct lighting of the VisBuffer surfaces: sun, spot and rect lights through inline RayQuery
// shadow rays, added to the emission the resolve pass wrote.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/gbuffer.slang";
import "common/lighting.slang";
import "common/random.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<DirectParams> gParams;

[shader("compute")]
[numthreads(8, 8, 1)]
void directMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    GBufferPixel g = loadGBuffer(gParams.gbuffer, id.xy);
    if (!g.valid || (frame.flags & kFrameDirectLighting) == 0)
    {
        return;
    }
    Random random = Random(id.xy, frame.frameIndex, 0);
    float3 v = -normalize(g.position);
    float3 lit = directLighting(frame, g.position, g.geometricNormal, v, g.material, true, random);
    float4 radiance = gStorageTextures[gParams.radiance][id.xy];
    gStorageTextures[gParams.radiance][id.xy] = float4(radiance.rgb + lit, 1.0);
}
