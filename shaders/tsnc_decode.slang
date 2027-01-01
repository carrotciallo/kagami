// SPDX-License-Identifier: Apache-2.0
// Runtime portable Vulkan 1.4 TSNC neural texture set decoder and GPU mip-chain generator.
//   tsncDecodeMapsMain:    samples up to 5 BC1_RGB_UNORM latent planes, runs the 16 -> 32 -> 32 -> 16
//                          ReLU MLP with LDS-cached FP16 weights, and packs up to 4 RGBA8 mip-0 maps
//                          into a device-local scratch buffer.
//   tsncMipDownsampleMain: 2x2 box downsample for RGBA8 mip levels (linear-light for sRGB color maps,
//                          unit-vector renormalization for tangent-space normal maps).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";

[[vk::push_constant]] ConstantBuffer<TsncDecodeParams> gDecode;
[[vk::push_constant]] ConstantBuffer<TsncMipParams> gMip;

static const uint kInputDim = 16u;
static const uint kHidden1 = 32u;
static const uint kHidden2 = 32u;
static const uint kOutputDim = 16u;

static const uint kW1Offset = 0u;
static const uint kB1Offset = kW1Offset + kInputDim * kHidden1;
static const uint kW2Offset = kB1Offset + kHidden1;
static const uint kB2Offset = kW2Offset + kHidden1 * kHidden2;
static const uint kW3Offset = kB2Offset + kHidden2;
static const uint kB3Offset = kW3Offset + kHidden2 * kOutputDim;

groupshared float gWeights[kTsncWeightCount];

uint packRgba8(float4 c)
{
    uint4 q = uint4(saturate(c) * 255.0 + 0.5);
    return q.x | (q.y << 8u) | (q.z << 16u) | (q.w << 24u);
}

float4 unpackRgba8(uint p)
{
    return float4(
        float(p & 0xFFu),
        float((p >> 8u) & 0xFFu),
        float((p >> 16u) & 0xFFu),
        float((p >> 24u) & 0xFFu)) * (1.0 / 255.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void tsncDecodeMapsMain(uint3 id : SV_DispatchThreadID, uint localId : SV_GroupIndex)
{
    for (uint pair = localId; pair < kTsncWeightCount / 2u; pair += 64u)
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
    [ForceUnroll]
    for (uint k = 0u; k < kTsncMaxLatents; ++k)
    {
        if (k < gDecode.latentCount)
        {
            float3 c = gSampledTextures[gDecode.latentTextures[k]].SampleLevel(samp, uv, 0.0).rgb;
            x[k * 3u + 0u] = c.x;
            x[k * 3u + 1u] = c.y;
            x[k * 3u + 2u] = c.z;
        }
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

    // Layer 3: 32 -> 16 (linear)
    float y[kOutputDim];
    for (uint o = 0u; o < kOutputDim; ++o)
    {
        float sum = gWeights[kB3Offset + o];
        [ForceUnroll]
        for (uint i = 0u; i < kHidden2; ++i)
        {
            sum += h2[i] * gWeights[kW3Offset + i * kOutputDim + o];
        }
        y[o] = sum;
    }

    uint texel = id.y * gDecode.width + id.x;
    [ForceUnroll]
    for (uint m = 0u; m < kTsncMaxMaps; ++m)
    {
        if (m < gDecode.mapCount)
        {
            uint packed = gDecode.mapPacked[m];
            uint chOff = packed & 0xFFu;
            uint chCnt = (packed >> 8u) & 0xFFu;
            uint flags = packed >> 16u;

            float4 rgba = float4(0.0, 0.0, 0.0, 1.0);
            if (chCnt >= 1u)
            {
                rgba.x = y[chOff + 0u];
            }
            if (chCnt >= 2u)
            {
                rgba.y = y[chOff + 1u];
            }
            if (chCnt >= 3u)
            {
                rgba.z = y[chOff + 2u];
            }
            if (chCnt >= 4u)
            {
                rgba.w = y[chOff + 3u];
            }

            if ((flags & kTsncMapReconstructNormalZ) != 0u)
            {
                if (chCnt == 2u)
                {
                    float2 nxy = saturate(rgba.xy) * 2.0 - 1.0;
                    float nz = sqrt(max(1.0 - dot(nxy, nxy), 0.0));
                    rgba.xyz = float3(nxy, nz) * 0.5 + 0.5;
                }
                else
                {
                    float3 n = saturate(rgba.xyz) * 2.0 - 1.0;
                    float len = length(n);
                    n = len > 1e-4 ? (n / len) : float3(0.0, 0.0, 1.0);
                    rgba.xyz = n * 0.5 + 0.5;
                }
            }
            if ((flags & kTsncMapLinearToSrgb) != 0u)
            {
                rgba.rgb = float3(srgbEncode(rgba.x), srgbEncode(rgba.y), srgbEncode(rgba.z));
            }

            gDecode.outputBuffer[gDecode.mapBaseOffset[m] + texel] = packRgba8(rgba);
        }
    }
}

[shader("compute")]
[numthreads(8, 8, 1)]
void tsncMipDownsampleMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gMip.dstWidth || id.y >= gMip.dstHeight)
    {
        return;
    }

    uint x0 = id.x * 2u;
    uint y0 = id.y * 2u;
    uint x1 = min(x0 + 1u, gMip.srcWidth - 1u);
    uint y1 = min(y0 + 1u, gMip.srcHeight - 1u);

    float4 c00 = unpackRgba8(gMip.src[y0 * gMip.srcWidth + x0]);
    float4 c10 = unpackRgba8(gMip.src[y0 * gMip.srcWidth + x1]);
    float4 c01 = unpackRgba8(gMip.src[y1 * gMip.srcWidth + x0]);
    float4 c11 = unpackRgba8(gMip.src[y1 * gMip.srcWidth + x1]);

    float4 outColor;
    if ((gMip.flags & kTsncMapSrgb) != 0u)
    {
        float3 lin = 0.25 * (srgbDecode(c00.rgb) + srgbDecode(c10.rgb) +
                             srgbDecode(c01.rgb) + srgbDecode(c11.rgb));
        outColor = float4(srgbEncode(lin.x), srgbEncode(lin.y), srgbEncode(lin.z),
                          0.25 * (c00.a + c10.a + c01.a + c11.a));
    }
    else if ((gMip.flags & kTsncMapReconstructNormalZ) != 0u)
    {
        float3 n = (c00.rgb + c10.rgb + c01.rgb + c11.rgb) * 2.0 - 4.0;
        float len = length(n);
        n = len > 1e-4 ? (n / len) : float3(0.0, 0.0, 1.0);
        outColor = float4(n * 0.5 + 0.5, 0.25 * (c00.a + c10.a + c01.a + c11.a));
    }
    else
    {
        outColor = 0.25 * (c00 + c10 + c01 + c11);
    }

    gMip.dst[id.y * gMip.dstWidth + id.x] = packRgba8(outColor);
}
