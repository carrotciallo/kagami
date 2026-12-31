// SPDX-License-Identifier: Apache-2.0
// Portable Vulkan 1.4 TSNC decoder (standard FMA, zero vendor or matrix extensions).
// Samples the hardware BC1_RGB_UNORM latent pyramid via gSampledTextures and runs the
// 16 -> 32 -> 32 -> 16 ReLU MLP with workgroup-shared FP16 weights unpacked into LDS.

import "kagami/shader_lib/bindless.slang";
import "tsnc_common.slang";

[[vk::push_constant]] ConstantBuffer<TsncDecodeParams> gDecode;

groupshared float gWeights[kWeightCount];

[shader("compute")]
[numthreads(8, 8, 1)]
void tsncDecodeFmaMain(uint3 id : SV_DispatchThreadID, uint localId : SV_GroupIndex)
{
    for (uint pair = localId; pair < kWeightCount / 2u; pair += 64u)
    {
        float2 w = unpackHalfPair(gDecode.weightsFp16[pair]);
        gWeights[pair * 2u + 0u] = w.x;
        gWeights[pair * 2u + 1u] = w.y;
    }
    GroupMemoryBarrierWithGroupSync();

    if (id.x >= gDecode.width || id.y >= gDecode.height)
    {
        return;
    }

    float2 uv = (float2(id.xy) + 0.5) / float2(gDecode.width, gDecode.height);
    SamplerState samp = gSamplers[gDecode.samplerSlot];

    float x[kInputDim];
    [ForceUnroll]
    for (uint i = 0u; i < kInputDim; ++i)
    {
        x[i] = 0.0;
    }
    for (uint k = 0u; k < gDecode.latentCount; ++k)
    {
        float3 c = gSampledTextures[gDecode.latentTextures[k]].SampleLevel(samp, uv, gDecode.lod).rgb;
        x[k * 3u + 0u] = c.x;
        x[k * 3u + 1u] = c.y;
        x[k * 3u + 2u] = c.z;
    }

    // Layer 1: 16 -> 32 + ReLU
    float h1[kHidden1];
    for (uint j = 0u; j < kHidden1; ++j)
    {
        float sum = gWeights[kB1Offset + j];
        [ForceUnroll]
        for (uint i = 0u; i < kInputDim; ++i)
        {
            sum += x[i] * gWeights[kW1Offset + i * kHidden1 + j];
        }
        h1[j] = max(sum, 0.0);
    }

    // Layer 2: 32 -> 32 + ReLU
    float h2[kHidden2];
    for (uint j = 0u; j < kHidden2; ++j)
    {
        float sum = gWeights[kB2Offset + j];
        [ForceUnroll]
        for (uint i = 0u; i < kHidden1; ++i)
        {
            sum += h1[i] * gWeights[kW2Offset + i * kHidden2 + j];
        }
        h2[j] = max(sum, 0.0);
    }

    // Layer 3: 32 -> channelCount (linear)
    uint outBase = (id.y * gDecode.width + id.x) * gDecode.channelCount;
    for (uint o = 0u; o < gDecode.channelCount; ++o)
    {
        float sum = gWeights[kB3Offset + o];
        [ForceUnroll]
        for (uint i = 0u; i < kHidden2; ++i)
        {
            sum += h2[i] * gWeights[kW3Offset + i * kOutputDim + o];
        }
        gDecode.outputPixels[outBase + o] = sum;
    }
}
