// SPDX-License-Identifier: Apache-2.0
// Cross-vendor VK_KHR_cooperative_matrix (16x16x16 FP16) TSNC tile decoder.
// Uses the exact same packed FP16 weight buffer and hardware BC1 latent pyramid as tsnc_decode.slang.
// Each 8x8 tile is one 64-invocation workgroup of two Wave32 subgroups (32 pixels = two 16x16 M-tiles
// per subgroup). Requires rhi::OptionalFeatures::cooperativeMatrix and requiredSubgroupSize = 32.

import "kagami/shader_lib/bindless.slang";
import "tsnc_common.slang";

using namespace linalg;

[[vk::push_constant]] ConstantBuffer<TsncDecodeParams> gDecode;

static const uint kTile = 16u;
static const uint kPixelsPerGroup = 64u;
static const uint kPixelsPerSubgroup = 32u;

typealias MatA = CoopMat<half, MemoryScope.Subgroup, kTile, kTile, CoopMatMatrixUse.MatrixA>;
typealias MatB = CoopMat<half, MemoryScope.Subgroup, kTile, kTile, CoopMatMatrixUse.MatrixB>;
typealias MatC = CoopMat<half, MemoryScope.Subgroup, kTile, kTile, CoopMatMatrixUse.MatrixAccumulator>;

// Unpacked FP16 weights in LDS + broadcasted bias rows (16 rows each) for direct MatC loads.
groupshared half gW1[kInputDim * kHidden1];
groupshared half gB1[kTile * kHidden1];
groupshared half gW2[kHidden1 * kHidden2];
groupshared half gB2[kTile * kHidden2];
groupshared half gW3[kHidden2 * kOutputDim];
groupshared half gB3[kTile * kOutputDim];

// Per-tile activations: 64 pixels x 32 channels (reused across layers).
groupshared half gActA[kPixelsPerGroup * kHidden1];
groupshared half gActB[kPixelsPerGroup * kHidden2];

void loadWeightsToLds(uint localId)
{
    // Unpack packed uint (two fp16 per uint) from the shared TsncAsset weight buffer.
    for (uint pair = localId; pair < (kInputDim * kHidden1) / 2u; pair += kPixelsPerGroup)
    {
        float2 v = unpackHalfPair(gDecode.weightsFp16[(kW1Offset >> 1u) + pair]);
        gW1[pair * 2u + 0u] = half(v.x);
        gW1[pair * 2u + 1u] = half(v.y);
    }
    for (uint pair = localId; pair < kHidden1 / 2u; pair += kPixelsPerGroup)
    {
        float2 v = unpackHalfPair(gDecode.weightsFp16[(kB1Offset >> 1u) + pair]);
        [ForceUnroll]
        for (uint r = 0u; r < kTile; ++r)
        {
            gB1[r * kHidden1 + pair * 2u + 0u] = half(v.x);
            gB1[r * kHidden1 + pair * 2u + 1u] = half(v.y);
        }
    }
    for (uint pair = localId; pair < (kHidden1 * kHidden2) / 2u; pair += kPixelsPerGroup)
    {
        float2 v = unpackHalfPair(gDecode.weightsFp16[(kW2Offset >> 1u) + pair]);
        gW2[pair * 2u + 0u] = half(v.x);
        gW2[pair * 2u + 1u] = half(v.y);
    }
    for (uint pair = localId; pair < kHidden2 / 2u; pair += kPixelsPerGroup)
    {
        float2 v = unpackHalfPair(gDecode.weightsFp16[(kB2Offset >> 1u) + pair]);
        [ForceUnroll]
        for (uint r = 0u; r < kTile; ++r)
        {
            gB2[r * kHidden2 + pair * 2u + 0u] = half(v.x);
            gB2[r * kHidden2 + pair * 2u + 1u] = half(v.y);
        }
    }
    for (uint pair = localId; pair < (kHidden2 * kOutputDim) / 2u; pair += kPixelsPerGroup)
    {
        float2 v = unpackHalfPair(gDecode.weightsFp16[(kW3Offset >> 1u) + pair]);
        gW3[pair * 2u + 0u] = half(v.x);
        gW3[pair * 2u + 1u] = half(v.y);
    }
    for (uint pair = localId; pair < kOutputDim / 2u; pair += kPixelsPerGroup)
    {
        float2 v = unpackHalfPair(gDecode.weightsFp16[(kB3Offset >> 1u) + pair]);
        [ForceUnroll]
        for (uint r = 0u; r < kTile; ++r)
        {
            gB3[r * kOutputDim + pair * 2u + 0u] = half(v.x);
            gB3[r * kOutputDim + pair * 2u + 1u] = half(v.y);
        }
    }
}

MatC reluTile(MatC m)
{
    for (uint i = 0u; i < MatC.GetLength(); ++i)
    {
        m[i] = max(m[i], half(0.0));
    }
    return m;
}

[shader("compute")]
[numthreads(kPixelsPerGroup, 1, 1)]
void tsncDecodeWmmaMain(uint3 groupId : SV_GroupID, uint localId : SV_GroupIndex)
{
    loadWeightsToLds(localId);

    uint2 pixel = groupId.xy * 8u + uint2(localId % 8u, localId / 8u);
    bool inBounds = pixel.x < gDecode.width && pixel.y < gDecode.height;
    uint2 clampedPixel = min(pixel, uint2(gDecode.width - 1u, gDecode.height - 1u));
    float2 uv = (float2(clampedPixel) + 0.5) / float2(gDecode.width, gDecode.height);
    SamplerState samp = gSamplers[gDecode.samplerSlot];

    uint featBase = localId * kInputDim;
    [ForceUnroll]
    for (uint i = 0u; i < kInputDim; ++i)
    {
        gActA[featBase + i] = half(0.0);
    }
    for (uint k = 0u; k < gDecode.latentCount; ++k)
    {
        float3 c = gSampledTextures[gDecode.latentTextures[k]].SampleLevel(samp, uv, gDecode.lod).rgb;
        gActA[featBase + k * 3u + 0u] = half(c.x);
        gActA[featBase + k * 3u + 1u] = half(c.y);
        gActA[featBase + k * 3u + 2u] = half(c.z);
    }
    GroupMemoryBarrierWithGroupSync();

    uint subgroup = localId / 32u;
    uint rowBase = subgroup * kPixelsPerSubgroup;

    // Layer 1: (32 x 16) * (16 x 32) -> (32 x 32) + ReLU into gActB
    [ForceUnroll]
    for (uint m = 0u; m < 2u; ++m)
    {
        uint row = rowBase + m * kTile;
        MatA a = MatA.Load<CoopMatMatrixLayout.RowMajor>(gActA, row * kInputDim, kInputDim);
        [ForceUnroll]
        for (uint n = 0u; n < 2u; ++n)
        {
            uint col = n * kTile;
            MatB b = MatB.Load<CoopMatMatrixLayout.RowMajor>(gW1, col, kHidden1);
            MatC c = MatC.Load<CoopMatMatrixLayout.RowMajor>(gB1, col, kHidden1);
            c = coopMatMulAdd<half, false>(a, b, c);
            c = reluTile(c);
            c.Store<CoopMatMatrixLayout.RowMajor>(gActB, row * kHidden1 + col, kHidden1);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // Layer 2: (32 x 32) * (32 x 32) -> (32 x 32) + ReLU into gActA
    [ForceUnroll]
    for (uint m = 0u; m < 2u; ++m)
    {
        uint row = rowBase + m * kTile;
        MatA a0 = MatA.Load<CoopMatMatrixLayout.RowMajor>(gActB, row * kHidden1 + 0u, kHidden1);
        MatA a1 = MatA.Load<CoopMatMatrixLayout.RowMajor>(gActB, row * kHidden1 + kTile, kHidden1);
        [ForceUnroll]
        for (uint n = 0u; n < 2u; ++n)
        {
            uint col = n * kTile;
            MatB b0 = MatB.Load<CoopMatMatrixLayout.RowMajor>(gW2, 0u * kHidden2 + col, kHidden2);
            MatB b1 = MatB.Load<CoopMatMatrixLayout.RowMajor>(gW2, kTile * kHidden2 + col, kHidden2);
            MatC c = MatC.Load<CoopMatMatrixLayout.RowMajor>(gB2, col, kHidden2);
            c = coopMatMulAdd<half, false>(a0, b0, c);
            c = coopMatMulAdd<half, false>(a1, b1, c);
            c = reluTile(c);
            c.Store<CoopMatMatrixLayout.RowMajor>(gActA, row * kHidden2 + col, kHidden2);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // Layer 3: (32 x 32) * (32 x 16) -> (32 x 16) linear into gActB
    [ForceUnroll]
    for (uint m = 0u; m < 2u; ++m)
    {
        uint row = rowBase + m * kTile;
        MatA a0 = MatA.Load<CoopMatMatrixLayout.RowMajor>(gActA, row * kHidden2 + 0u, kHidden2);
        MatA a1 = MatA.Load<CoopMatMatrixLayout.RowMajor>(gActA, row * kHidden2 + kTile, kHidden2);
        MatB b0 = MatB.Load<CoopMatMatrixLayout.RowMajor>(gW3, 0u * kOutputDim, kOutputDim);
        MatB b1 = MatB.Load<CoopMatMatrixLayout.RowMajor>(gW3, kTile * kOutputDim, kOutputDim);
        MatC c = MatC.Load<CoopMatMatrixLayout.RowMajor>(gB3, 0u, kOutputDim);
        c = coopMatMulAdd<half, false>(a0, b0, c);
        c = coopMatMulAdd<half, false>(a1, b1, c);
        c.Store<CoopMatMatrixLayout.RowMajor>(gActB, row * kOutputDim, kOutputDim);
    }
    GroupMemoryBarrierWithGroupSync();

    if (inBounds)
    {
        uint outBase = (pixel.y * gDecode.width + pixel.x) * gDecode.channelCount;
        uint ldsBase = localId * kOutputDim;
        for (uint o = 0u; o < gDecode.channelCount; ++o)
        {
            gDecode.outputPixels[outBase + o] = float(gActB[ldsBase + o]);
        }
    }
}
