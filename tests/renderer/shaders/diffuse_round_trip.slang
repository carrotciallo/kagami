// SPDX-License-Identifier: Apache-2.0
import "kagami/shader_lib/bindless.slang";
import "common/bsdf.slang";

struct ProbeParams
{
    float4* results;
    uint factor;
    uint signal;
};

[[vk::push_constant]] ConstantBuffer<ProbeParams> gParams;

[shader("compute")]
[numthreads(8, 8, 1)]
void splitMain(uint3 id : SV_DispatchThreadID)
{
    // Alternate saturated and dark opaque Lambert albedos, with one channel below
    // the floor and one at zero. Neither variance in light nor filtering is needed.
    bool dark = ((id.x ^ id.y) & 1u) != 0u;
    float3 albedo = dark ? float3(0.0313, 0.0004, 0.0) : float3(0.731, 0.287, 0.119);
    float3 radiance = albedo * float3(0.87, 1.23, 1.61);
    DiffuseSignal split = demodulateDiffuse(radiance, albedo);
    gStorageTextures[gParams.factor][id.xy] = float4(split.factor, 0.0);
    gStorageTextures[gParams.signal][id.xy] = float4(split.demodulated, 0.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void reconstructMain(uint3 id : SV_DispatchThreadID)
{
    float3 factor = gStorageTextures[gParams.factor][id.xy].rgb;
    float3 signal = gStorageTextures[gParams.signal][id.xy].rgb;
    uint offset = 3u * (8u * id.y + id.x);
    gParams.results[offset] = float4(remodulateDiffuse(signal, factor), 0.0);
    gParams.results[offset + 1u] = float4(factor, 0.0);
    gParams.results[offset + 2u] = float4(signal, 0.0);
}
