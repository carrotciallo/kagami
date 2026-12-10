// SPDX-License-Identifier: Apache-2.0
// 3D textures (docs/rendering.md §8.3): one pass fills a volume through its storage slot, a second
// samples it trilinearly through its sampled slot.

import "kagami/shader_lib/bindless.slang";

struct VolumeParams
{
    float4* output;
    uint storage;
    uint sampled;
    uint samplerIndex;
    uint size; // Texels per axis.
};

[[vk::push_constant]] ConstantBuffer<VolumeParams> gParams;

float4 texelValue(uint3 t)
{
    return float4(float(t.x), float(t.y), float(t.z), 1.0);
}

[shader("compute")]
[numthreads(4, 4, 4)]
void fillMain(uint3 id : SV_DispatchThreadID)
{
    if (all(id < gParams.size))
    {
        gStorageTextures3D[gParams.storage][id] = texelValue(id);
    }
}

// Thread i samples between texel centers: x at i/2 + 0.5 texels, y and z at texel centers.
[shader("compute")]
[numthreads(8, 1, 1)]
void sampleMain(uint3 id : SV_DispatchThreadID)
{
    float size = float(gParams.size);
    float3 uvw = (float3(0.5 * float(id.x), float(id.x % gParams.size), float(gParams.size - 1)) + 0.5) / size;
    gParams.output[id.x] = gSampledTextures3D[NonUniformResourceIndex(gParams.sampled)].SampleLevel(
        gSamplers[gParams.samplerIndex], uvw, 0.0);
}
