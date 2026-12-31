// SPDX-License-Identifier: Apache-2.0
// Shared constants and scalar-layout structs for Kagami TSNC shaders.
// Mirrors tools/tsnc/tsnc_common.hpp bit for bit.

static const uint kMaxLatents = 5u;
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
static const uint kWeightCount = kB3Offset + kOutputDim; // 2128

static const float kLatentGradScale = 1048576.0;

static const uint kTrainFlagFreezeLatents = 1u << 0u;
static const uint kTrainFlagInjectNoise = 1u << 1u;
static const uint kTrainFlagFullGrid = 1u << 2u;

struct TsncLayout
{
    uint width;
    uint height;
    uint channelCount;
    uint latentCount;
    uint latentWidth[kMaxLatents];
    uint latentHeight[kMaxLatents];
    uint latentFloatOffset[kMaxLatents];
    float channelWeight[kOutputDim];
};

struct TsncTrainParams
{
    TsncLayout* layout;
    float* targetPixels;
    float* latentRead;
    int* latentGrad;
    float* weights;
    float* partialWeightGrads;
    uint stepSeed;
    uint batchGroups;
    uint samplesPerThread;
    uint flags;
};

struct TsncAdamWeightsParams
{
    float* weights;
    float* partialWeightGrads;
    float* adamM;
    float* adamV;
    uint* weightsFp16;
    uint batchGroups;
    uint totalSamples;
    float lr;
    float beta1Pow;
    float beta2Pow;
    uint pad;
};

struct TsncAdamLatentsParams
{
    float* latentFloat;
    float* latentQuantized;
    int* latentGrad;
    float* adamM;
    float* adamV;
    uint totalFloats;
    uint copyToQuantized;
    float lr;
    float beta1Pow;
    float beta2Pow;
    float invGradScale;
};

struct TsncBc1ProjectParams
{
    float* latentFloat;
    float* latentQuantized;
    uint2* bc1Blocks;
    uint width;
    uint height;
    uint floatOffset;
    uint blockOffset;
};

struct TsncDecodeParams
{
    uint latentTextures[kMaxLatents];
    uint samplerSlot;
    uint width;
    uint height;
    uint channelCount;
    uint latentCount;
    uint* weightsFp16;
    float* outputPixels;
    float lod;
    uint pad;
};

float2 unpackHalfPair(uint packed)
{
    return spirv_asm { result:$$float2 = OpExtInst glsl450 UnpackHalf2x16 $packed };
}

uint packHalfPair(float2 v)
{
    float2 clamped = clamp(v, -65504.0, 65504.0);
    return spirv_asm { result:$$uint = OpExtInst glsl450 PackHalf2x16 $clamped };
}

// RGB565 encode/decode matching Vulkan VK_FORMAT_BC1_RGB_UNORM_BLOCK hardware expansion.
uint encodeRgb565(float3 c)
{
    float3 s = saturate(c);
    uint r = min(uint(floor(s.r * 31.0 + 0.5)), 31u);
    uint g = min(uint(floor(s.g * 63.0 + 0.5)), 63u);
    uint b = min(uint(floor(s.b * 31.0 + 0.5)), 31u);
    return (r << 11u) | (g << 5u) | b;
}

float3 decodeRgb565(uint c)
{
    uint r = (c >> 11u) & 31u;
    uint g = (c >> 5u) & 63u;
    uint b = c & 31u;
    return float3(float(r) / 31.0, float(g) / 63.0, float(b) / 31.0);
}
