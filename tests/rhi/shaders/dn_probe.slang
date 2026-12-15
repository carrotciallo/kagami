// SPDX-License-Identifier: Apache-2.0
// RFC 0005 §4.4 cooperative-matrix throughput probe: a per-pixel 32 → H → 16 MLP (H = 16: 768
// MACs per pixel, H = 32: 1,536) on VK_KHR_cooperative_matrix, alone and fused with a mock 3×3
// À-Trous iteration that reads guide planes shaped like the denoiser's. Weights are random; the
// probe measures cost and fp16 accuracy, not filter quality.
//
// Every kernel runs 64 invocations per 8×8 pixel tile with a required subgroup size of 32:
// subgroup 0 covers tile rows 0–3, subgroup 1 rows 4–7. Each subgroup owns 32 pixels, two
// 16-row M tiles.

import "kagami/shader_lib/bindless.slang";

using namespace linalg;

struct DnProbeParams
{
    uint position; // Storage slots of the Rgba16F guide planes.
    uint normal;
    uint diffuse;
    uint specular;
    uint fast;
    uint targetDiffuse; // Mock À-Trous outputs (Rgba16F).
    uint targetSpecular;
    uint parameters; // MLP outputs 0–3, squashed to [0, 1] (Rgba8).
    uint2 extent;
    half* weights;   // dnProbeWeightOffset() layout, row-major K × N.
    half* outputs;   // Optional: all 16 MLP outputs per pixel, row-major by pixel.
};

[[vk::push_constant]] ConstantBuffer<DnProbeParams> gParams;

static const uint kFeatures = 32;
static const uint kOutputs = 16;
static const uint kTile = 16;
static const uint kPixelsPerSubgroup = 32;

typealias MatA = CoopMat<half, MemoryScope.Subgroup, kTile, kTile, CoopMatMatrixUse.MatrixA>;
typealias MatB = CoopMat<half, MemoryScope.Subgroup, kTile, kTile, CoopMatMatrixUse.MatrixB>;
typealias MatC = CoopMat<half, MemoryScope.Subgroup, kTile, kTile, CoopMatMatrixUse.MatrixAccumulator>;

// Weight buffer layout in halves for hidden width H: W1 (32 × H), b1 (16 × H, the bias row
// repeated so a tile load broadcasts it), W2 (H × 16), b2 (16 × 16, repeated likewise).
uint weightCount(uint hidden) { return 64 * hidden + kTile * kOutputs; }

groupshared half gWeights[64 * 32 + kTile * kOutputs];
// Per subgroup: features (32 px × 32) and hidden activations (32 px × H). The outputs reuse
// gFeatures (64 px × 16).
groupshared half gFeatures[2 * kPixelsPerSubgroup * kFeatures];
groupshared half gHidden[2 * kPixelsPerSubgroup * 32];

uint hashTexel(uint2 pixel, uint plane)
{
    uint h = pixel.x * 73856093u ^ pixel.y * 19349663u ^ plane * 83492791u;
    h = (h ^ 61u) ^ (h >> 16);
    h *= 9u;
    h ^= h >> 4;
    h *= 0x27d4eb2du;
    return h ^ (h >> 15);
}

// Multiples of 1/256 in [-1, 1): exact in fp16, so the CPU reference sees the stored values.
float4 texelValue(uint2 pixel, uint plane)
{
    float4 v;
    [unroll]
    for (uint c = 0; c < 4; ++c)
    {
        v[c] = float(int(hashTexel(pixel, plane * 4 + c) & 511u) - 256) / 256.0;
    }
    return v;
}

uint2 tilePixel(uint3 group, uint index)
{
    return group.xy * 8 + uint2(index % 8, index / 8);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void dnProbeInitMain(uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    DnProbeParams p = gParams;
    uint2 pixel = tilePixel(group, index);
    if (any(pixel >= p.extent))
    {
        return;
    }
    gStorageTextures[p.position][pixel] = texelValue(pixel, 0);
    gStorageTextures[p.normal][pixel] = texelValue(pixel, 1);
    gStorageTextures[p.diffuse][pixel] = texelValue(pixel, 2);
    gStorageTextures[p.specular][pixel] = texelValue(pixel, 3);
    gStorageTextures[p.fast][pixel] = texelValue(pixel, 4);
}

struct Center
{
    float4 position;
    float4 normal;
    float4 diffuse;
    float4 specular;
    float4 fast;
};

Center loadCenter(DnProbeParams p, uint2 pixel)
{
    Center c;
    c.position = gStorageTextures[p.position][pixel];
    c.normal = gStorageTextures[p.normal][pixel];
    c.diffuse = gStorageTextures[p.diffuse][pixel];
    c.specular = gStorageTextures[p.specular][pixel];
    c.fast = gStorageTextures[p.fast][pixel];
    return c;
}

// Mock dn_atrous step 1: 3×3 B3 taps with plane, normal and luminance edge-stopping on both
// signals; the same reads and writes per pixel as the real pass, simpler weights.
void mockAtrous(DnProbeParams p, Center c, uint2 pixel)
{
    static const int2 kOffsets[8] = { int2(-1, -1), int2(0, -1), int2(1, -1), int2(-1, 0),
                                      int2(1, 0), int2(-1, 1), int2(0, 1), int2(1, 1) };
    static const float kWeights[8] = { 0.0625, 0.125, 0.0625, 0.125, 0.125, 0.0625, 0.125, 0.0625 };
    float3 sumD = 0.25 * c.diffuse.rgb;
    float3 sumS = 0.25 * c.specular.rgb;
    float wD = 0.25;
    float wS = 0.25;
    float lumD = dot(c.diffuse.rgb, float3(0.2627, 0.678, 0.0593));
    float lumS = dot(c.specular.rgb, float3(0.2627, 0.678, 0.0593));
    float invSigmaD = 1.0 / (4.0 * abs(c.fast.x) + 1e-3);
    float invSigmaS = 1.0 / (4.0 * abs(c.fast.z) + 1e-3);
    [unroll]
    for (int i = 0; i < 8; ++i)
    {
        uint2 q = uint2(clamp(int2(pixel) + kOffsets[i], int2(0), int2(p.extent) - 1));
        float4 tp = gStorageTextures[p.position][q];
        float4 tn = gStorageTextures[p.normal][q];
        float4 td = gStorageTextures[p.diffuse][q];
        float4 ts = gStorageTextures[p.specular][q];
        float plane = exp(-abs(dot(c.normal.xyz, tp.xyz - c.position.xyz)) * 8.0);
        float w = kWeights[i] * plane * pow(saturate(dot(c.normal.xyz, tn.xyz) * 0.5 + 0.5), 8.0);
        float dw = w * exp(-abs(dot(td.rgb, float3(0.2627, 0.678, 0.0593)) - lumD) * invSigmaD);
        float sw = w * exp(-abs(dot(ts.rgb, float3(0.2627, 0.678, 0.0593)) - lumS) * invSigmaS);
        sumD += dw * td.rgb;
        sumS += sw * ts.rgb;
        wD += dw;
        wS += sw;
    }
    gStorageTextures[p.targetDiffuse][pixel] = float4(sumD / wD, c.diffuse.w);
    gStorageTextures[p.targetSpecular][pixel] = float4(sumS / wS, c.specular.w);
}

// The 32 features: the 20 centre values, then 12 pairwise products of them.
void storeFeatures(Center c, uint row)
{
    float f[20] = { c.diffuse.x, c.diffuse.y, c.diffuse.z, c.diffuse.w,
                    c.specular.x, c.specular.y, c.specular.z, c.specular.w,
                    c.normal.x, c.normal.y, c.normal.z, c.normal.w,
                    c.position.x, c.position.y, c.position.z, c.position.w,
                    c.fast.x, c.fast.y, c.fast.z, c.fast.w };
    [unroll]
    for (uint i = 0; i < 20; ++i)
    {
        gFeatures[row * kFeatures + i] = half(f[i]);
    }
    [unroll]
    for (uint i = 0; i < 12; ++i)
    {
        gFeatures[row * kFeatures + 20 + i] = half(f[i] * f[i + 4]);
    }
}

MatC relu(MatC m)
{
    for (uint i = 0; i < MatC.GetLength(); ++i)
    {
        m[i] = max(m[i], half(0.0));
    }
    return m;
}

// Runs the MLP for this subgroup's 32 pixels. The outputs of invocation i land in gFeatures at
// i * 16: written after the barrier that ends every read of the features.
void mlp<let H : uint>(uint subgroup)
{
    uint features = subgroup * kPixelsPerSubgroup * kFeatures;
    uint hidden = subgroup * kPixelsPerSubgroup * 32;
    uint w1 = 0;
    uint b1 = kFeatures * H;
    uint w2 = b1 + kTile * H;
    uint b2 = w2 + H * kOutputs;
    [unroll]
    for (uint m = 0; m < 2; ++m)
    {
        [unroll]
        for (uint n = 0; n < H / kTile; ++n)
        {
            MatC acc = MatC.Load<CoopMatMatrixLayout.RowMajor>(gWeights, b1 + n * kTile, H);
            [unroll]
            for (uint k = 0; k < kFeatures / kTile; ++k)
            {
                MatA a = MatA.Load<CoopMatMatrixLayout.RowMajor>(
                    gFeatures, features + m * kTile * kFeatures + k * kTile, kFeatures);
                MatB b = MatB.Load<CoopMatMatrixLayout.RowMajor>(
                    gWeights, w1 + k * kTile * H + n * kTile, H);
                acc = coopMatMulAdd<half, false>(a, b, acc);
            }
            relu(acc).Store<CoopMatMatrixLayout.RowMajor>(gHidden, hidden + m * kTile * H + n * kTile, H);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    [unroll]
    for (uint m = 0; m < 2; ++m)
    {
        MatC acc = MatC.Load<CoopMatMatrixLayout.RowMajor>(gWeights, b2, kOutputs);
        [unroll]
        for (uint k = 0; k < H / kTile; ++k)
        {
            MatA a = MatA.Load<CoopMatMatrixLayout.RowMajor>(gHidden, hidden + m * kTile * H + k * kTile, H);
            MatB b = MatB.Load<CoopMatMatrixLayout.RowMajor>(gWeights, w2 + k * kTile * kOutputs, kOutputs);
            acc = coopMatMulAdd<half, false>(a, b, acc);
        }
        uint outputs = (subgroup * kPixelsPerSubgroup + m * kTile) * kOutputs;
        acc.Store<CoopMatMatrixLayout.RowMajor>(gFeatures, outputs, kOutputs);
    }
    GroupMemoryBarrierWithGroupSync();
}

void writeOutputs(DnProbeParams p, uint2 pixel, uint row)
{
    if (any(pixel >= p.extent))
    {
        return;
    }
    float4 squashed;
    [unroll]
    for (uint j = 0; j < 4; ++j)
    {
        squashed[j] = saturate(0.5 + 0.25 * float(gFeatures[row * kOutputs + j]));
    }
    gStorageTextures[p.parameters][pixel] = squashed;
    if (p.outputs == nullptr)
    {
        return;
    }
    uint base = (pixel.y * p.extent.x + pixel.x) * kOutputs;
    [unroll]
    for (uint j = 0; j < kOutputs; ++j)
    {
        p.outputs[base + j] = gFeatures[row * kOutputs + j];
    }
}

// Copies the weights to LDS, computes the features and, when fused, the mock À-Trous.
void runProbe<let H : uint, let Fused : bool>(uint3 group, uint index)
{
    DnProbeParams p = gParams;
    for (uint i = index; i < weightCount(H); i += 64)
    {
        gWeights[i] = p.weights[i];
    }
    uint2 pixel = tilePixel(group, index);
    uint2 clamped = min(pixel, p.extent - 1);
    Center c = loadCenter(p, clamped);
    if (Fused && all(pixel < p.extent))
    {
        mockAtrous(p, c, pixel);
    }
    // Full subgroups along X: invocation `index` is lane index % 32 of subgroup index / 32, so
    // each subgroup's 32 feature rows are rows index of its own LDS region.
    storeFeatures(c, index);
    GroupMemoryBarrierWithGroupSync();
    mlp<H>(index / kPixelsPerSubgroup);
    writeOutputs(p, pixel, index);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void dnProbeAtrousMain(uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    DnProbeParams p = gParams;
    uint2 pixel = tilePixel(group, index);
    if (all(pixel < p.extent))
    {
        mockAtrous(p, loadCenter(p, pixel), pixel);
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void dnProbeMlp16Main(uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    runProbe<16, false>(group, index);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void dnProbeMlp32Main(uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    runProbe<32, false>(group, index);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void dnProbeFused16Main(uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    runProbe<16, true>(group, index);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void dnProbeFused32Main(uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    runProbe<32, true>(group, index);
}
