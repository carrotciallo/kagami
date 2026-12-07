// SPDX-License-Identifier: Apache-2.0
// Phase 2 exit test: samples texels from bindless textures selected per thread and writes them
// to a buffer through its device address.

import "kagami/shader_lib/bindless.slang";

struct BindlessSampleParams
{
    float4* output;
    uint* textureIndices;
    uint samplerIndex;
    uint count;
};

[[vk::push_constant]] ConstantBuffer<BindlessSampleParams> gParams;

[shader("compute")]
[numthreads(64, 1, 1)]
void computeMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gParams.count)
    {
        return;
    }
    uint texture = gParams.textureIndices[id.x];
    // Texel centre of a 2x2 texture: thread i reads texel (i % 2, (i / 2) % 2).
    float2 uv = (float2(float(id.x % 2), float((id.x / 2) % 2)) + 0.5) / 2.0;
    gParams.output[id.x] = gSampledTextures[NonUniformResourceIndex(texture)].SampleLevel(
        gSamplers[gParams.samplerIndex], uv, 0.0);
}
