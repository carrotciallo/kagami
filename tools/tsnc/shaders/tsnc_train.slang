// SPDX-License-Identifier: Apache-2.0
// Kagami TSNC Vulkan Compute trainer using Slang Auto-Diff ([Differentiable] + bwd_diff).
// Fully vendor-agnostic SPIR-V 1.6 (no float-atomic or cooperative-vector extensions required):
// - tsncBc1ProjectMain: projects each 4x4 latent block onto a valid hardware BC1_RGB_UNORM block
//   using PCA axis + least-squares endpoint refinement and writes exact decompressed values for
//   BC1-aware straight-through training.
// - tsncTrainStepMain: evaluates the bilinear latent pyramid + 16->32->32->16 ReLU MLP and runs
//   Slang bwd_diff to accumulate per-workgroup weight gradients (groupshared, zero float atomics)
//   and fixed-point int atomic latent gradients.
// - tsncAdamWeightsMain / tsncAdamLatentsMain: Adam optimizer updates and FP16 weight export.

import "tsnc_common.slang";

static const uint kTrainGroupSize = 64u;
static const uint kMaxWavesPerGroup = 8u; // Covers Wave8 through Wave64.

uint pcgHash(uint v)
{
    uint state = v * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float hashUniform(inout uint rng)
{
    rng = pcgHash(rng);
    return float(rng >> 8u) * (1.0 / 16777216.0);
}

// --- Slang Auto-Diff primitives -----------------------------------------------------------------

[Differentiable]
float reluAct(float x)
{
    return x > 0.0 ? x : 0.0;
}

[Differentiable]
float neuron16(float x[kInputDim], float w[kInputDim], float b, no_diff bool act)
{
    float sum = b;
    [ForceUnroll]
    for (uint i = 0u; i < kInputDim; ++i)
    {
        sum += x[i] * w[i];
    }
    return act ? reluAct(sum) : sum;
}

[Differentiable]
float neuron32(float x[kHidden1], float w[kHidden1], float b, no_diff bool act)
{
    float sum = b;
    [ForceUnroll]
    for (uint i = 0u; i < kHidden1; ++i)
    {
        sum += x[i] * w[i];
    }
    return act ? reluAct(sum) : sum;
}

[Differentiable]
float3 bilerp3(float3 c00, float3 c10, float3 c01, float3 c11, no_diff float2 f)
{
    float3 top = lerp(c00, c10, f.x);
    float3 bot = lerp(c01, c11, f.x);
    return lerp(top, bot, f.y);
}

[Differentiable]
float channelLoss(float pred, no_diff float target, no_diff float weight)
{
    float diff = pred - target;
    return 0.5 * weight * diff * diff;
}

// --- Shared memory for tsncTrainStepMain --------------------------------------------------------

groupshared float gWeights[kWeightCount];
groupshared float gWeightGrad[kWeightCount];
groupshared float gWaveReduce[kMaxWavesPerGroup][kHidden1 + 1u];

void reduceRowIntoGrad(uint localId, uint waveCount, uint waveId, bool isFirstLane, uint baseOffset,
                       uint count, uint stride, float vals[kHidden1], float biasVal)
{
    // Sum each element within each wave, then combine across the 1-8 waves in this workgroup.
    [ForceUnroll]
    for (uint i = 0u; i < kHidden1; ++i)
    {
        if (i < count)
        {
            float s = WaveActiveSum(vals[i]);
            if (isFirstLane)
            {
                gWaveReduce[waveId][i] = s;
            }
        }
    }
    {
        float bs = WaveActiveSum(biasVal);
        if (isFirstLane)
        {
            gWaveReduce[waveId][count] = bs;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (localId < count)
    {
        float total = 0.0;
        for (uint w = 0u; w < waveCount; ++w)
        {
            total += gWaveReduce[w][localId];
        }
        gWeightGrad[baseOffset + localId * stride] += total;
    }
    else if (localId == count)
    {
        float total = 0.0;
        for (uint w = 0u; w < waveCount; ++w)
        {
            total += gWaveReduce[w][count];
        }
        // Bias offset is passed separately by the caller via the scratch slot below.
        gWaveReduce[0][count] = total;
    }
    GroupMemoryBarrierWithGroupSync();
}

void addLatentGrad(int* latentGrad, uint baseOffset, uint x, uint y, uint width, float3 grad)
{
    uint idx = baseOffset + (y * width + x) * 3u;
    float3 clamped = clamp(grad, -512.0, 512.0) * kLatentGradScale;
    int3 fixed = int3(round(clamped));
    if (fixed.x != 0)
    {
        InterlockedAdd(latentGrad[idx + 0u], fixed.x);
    }
    if (fixed.y != 0)
    {
        InterlockedAdd(latentGrad[idx + 1u], fixed.y);
    }
    if (fixed.z != 0)
    {
        InterlockedAdd(latentGrad[idx + 2u], fixed.z);
    }
}

uint wrapCoord(int v, uint size)
{
    int m = v % int(size);
    return uint(m < 0 ? m + int(size) : m);
}

float3 loadLatent3(float* buf, uint baseOffset, uint x, uint y, uint width)
{
    uint idx = baseOffset + (y * width + x) * 3u;
    return float3(buf[idx + 0u], buf[idx + 1u], buf[idx + 2u]);
}

// --- Entry 1: Slang Auto-Diff training step -----------------------------------------------------

[[vk::push_constant]] ConstantBuffer<TsncTrainParams> gTrain;

[shader("compute")]
[numthreads(kTrainGroupSize, 1, 1)]
void tsncTrainStepMain(uint3 groupId : SV_GroupID, uint localId : SV_GroupIndex)
{
    TsncLayout layout = *gTrain.layout;
    for (uint i = localId; i < kWeightCount; i += kTrainGroupSize)
    {
        gWeights[i] = gTrain.weights[i];
        gWeightGrad[i] = 0.0;
    }
    GroupMemoryBarrierWithGroupSync();

    uint laneCount = WaveGetLaneCount();
    uint waveCount = (kTrainGroupSize + laneCount - 1u) / laneCount;
    uint waveId = localId / laneCount;
    bool isFirstLane = WaveIsFirstLane();

    uint totalPixels = layout.width * layout.height;
    bool freezeLatents = (gTrain.flags & kTrainFlagFreezeLatents) != 0u;
    bool injectNoise = (gTrain.flags & kTrainFlagInjectNoise) != 0u;
    bool fullGrid = (gTrain.flags & kTrainFlagFullGrid) != 0u;

    uint rng = pcgHash(groupId.x * kTrainGroupSize + localId ^ pcgHash(gTrain.stepSeed));

    for (uint s = 0u; s < gTrain.samplesPerThread; ++s)
    {
        uint sampleIdx = (groupId.x * kTrainGroupSize + localId) * gTrain.samplesPerThread + s;
        uint pixelIndex = 0u;
        bool valid = true;
        if (fullGrid)
        {
            valid = sampleIdx < totalPixels;
            pixelIndex = valid ? sampleIdx : 0u;
        }
        else
        {
            // Stratified random sampling across the whole image.
            uint px = pcgHash(rng + 17u) % layout.width;
            rng = pcgHash(rng);
            uint py = pcgHash(rng + 31u) % layout.height;
            rng = pcgHash(rng);
            pixelIndex = py * layout.width + px;
        }

        uint px = pixelIndex % layout.width;
        uint py = pixelIndex / layout.width;
        float2 uv = (float2(px, py) + 0.5) / float2(layout.width, layout.height);

        // Sample latent pyramid (exact hardware Repeat + Linear convention).
        float x[kInputDim];
        [ForceUnroll]
        for (uint i = 0u; i < kInputDim; ++i)
        {
            x[i] = 0.0;
        }

        uint2 latX0[kMaxLatents];
        uint2 latY0[kMaxLatents];
        float2 latFrac[kMaxLatents];
        float3 c00Arr[kMaxLatents];
        float3 c10Arr[kMaxLatents];
        float3 c01Arr[kMaxLatents];
        float3 c11Arr[kMaxLatents];

        for (uint k = 0u; k < layout.latentCount; ++k)
        {
            uint lw = layout.latentWidth[k];
            uint lh = layout.latentHeight[k];
            uint off = layout.latentFloatOffset[k];
            float2 coord = uv * float2(lw, lh) - 0.5;
            int2 i0 = int2(floor(coord));
            float2 f = coord - float2(i0);
            uint x0 = wrapCoord(i0.x, lw);
            uint x1 = wrapCoord(i0.x + 1, lw);
            uint y0 = wrapCoord(i0.y, lh);
            uint y1 = wrapCoord(i0.y + 1, lh);
            latX0[k] = uint2(x0, x1);
            latY0[k] = uint2(y0, y1);
            latFrac[k] = f;
            c00Arr[k] = loadLatent3(gTrain.latentRead, off, x0, y0, lw);
            c10Arr[k] = loadLatent3(gTrain.latentRead, off, x1, y0, lw);
            c01Arr[k] = loadLatent3(gTrain.latentRead, off, x0, y1, lw);
            c11Arr[k] = loadLatent3(gTrain.latentRead, off, x1, y1, lw);
            float3 sampleVal = bilerp3(c00Arr[k], c10Arr[k], c01Arr[k], c11Arr[k], f);
            if (injectNoise)
            {
                // Mild RGB565-scale quantization jitter during warmup.
                float3 n = float3(hashUniform(rng), hashUniform(rng), hashUniform(rng)) - 0.5;
                sampleVal = saturate(sampleVal + n * float3(1.0 / 31.0, 1.0 / 63.0, 1.0 / 31.0));
            }
            x[k * 3u + 0u] = sampleVal.x;
            x[k * 3u + 1u] = sampleVal.y;
            x[k * 3u + 2u] = sampleVal.z;
        }

        // Forward: Layer 1 (16 -> 32, ReLU)
        float h1[kHidden1];
        for (uint j = 0u; j < kHidden1; ++j)
        {
            float wRow[kInputDim];
            [ForceUnroll]
            for (uint i = 0u; i < kInputDim; ++i)
            {
                wRow[i] = gWeights[kW1Offset + i * kHidden1 + j];
            }
            h1[j] = neuron16(x, wRow, gWeights[kB1Offset + j], true);
        }

        // Forward: Layer 2 (32 -> 32, ReLU)
        float h2[kHidden2];
        for (uint j = 0u; j < kHidden2; ++j)
        {
            float wRow[kHidden1];
            [ForceUnroll]
            for (uint i = 0u; i < kHidden1; ++i)
            {
                wRow[i] = gWeights[kW2Offset + i * kHidden2 + j];
            }
            h2[j] = neuron32(h1, wRow, gWeights[kB2Offset + j], true);
        }

        // Forward: Layer 3 (32 -> 16, linear) + Loss gradient via Slang bwd_diff
        float dY[kOutputDim];
        uint targetBase = pixelIndex * layout.channelCount;
        for (uint o = 0u; o < kOutputDim; ++o)
        {
            float wRow[kHidden2];
            [ForceUnroll]
            for (uint i = 0u; i < kHidden2; ++i)
            {
                wRow[i] = gWeights[kW3Offset + i * kOutputDim + o];
            }
            float pred = neuron32(h2, wRow, gWeights[kB3Offset + o], false);
            if (valid && o < layout.channelCount && layout.channelWeight[o] > 0.0)
            {
                float target = gTrain.targetPixels[targetBase + o];
                DifferentialPair<float> dpPred = diffPair(pred);
                bwd_diff(channelLoss)(dpPred, target, layout.channelWeight[o], 1.0);
                dY[o] = dpPred.d;
            }
            else
            {
                dY[o] = 0.0;
            }
        }

        // Backward: Layer 3 via Slang bwd_diff
        float dH2[kHidden2];
        [ForceUnroll]
        for (uint i = 0u; i < kHidden2; ++i)
        {
            dH2[i] = 0.0;
        }
        for (uint o = 0u; o < kOutputDim; ++o)
        {
            float wRow[kHidden2];
            [ForceUnroll]
            for (uint i = 0u; i < kHidden2; ++i)
            {
                wRow[i] = gWeights[kW3Offset + i * kOutputDim + o];
            }
            DifferentialPair<float[kHidden2]> dpH2 = diffPair(h2);
            DifferentialPair<float[kHidden2]> dpW = diffPair(wRow);
            DifferentialPair<float> dpB = diffPair(gWeights[kB3Offset + o]);
            bwd_diff(neuron32)(dpH2, dpW, dpB, false, dY[o]);
            [ForceUnroll]
            for (uint i = 0u; i < kHidden2; ++i)
            {
                dH2[i] += dpH2.d[i];
            }
            reduceRowIntoGrad(localId, waveCount, waveId, isFirstLane, kW3Offset + o, kHidden2, kOutputDim, dpW.d,
                              dpB.d);
            if (localId == 0u)
            {
                gWeightGrad[kB3Offset + o] += gWaveReduce[0][kHidden2];
            }
            GroupMemoryBarrierWithGroupSync();
        }

        // Backward: Layer 2 via Slang bwd_diff
        float dH1[kHidden1];
        [ForceUnroll]
        for (uint i = 0u; i < kHidden1; ++i)
        {
            dH1[i] = 0.0;
        }
        for (uint j = 0u; j < kHidden2; ++j)
        {
            float wRow[kHidden1];
            [ForceUnroll]
            for (uint i = 0u; i < kHidden1; ++i)
            {
                wRow[i] = gWeights[kW2Offset + i * kHidden2 + j];
            }
            DifferentialPair<float[kHidden1]> dpH1 = diffPair(h1);
            DifferentialPair<float[kHidden1]> dpW = diffPair(wRow);
            DifferentialPair<float> dpB = diffPair(gWeights[kB2Offset + j]);
            bwd_diff(neuron32)(dpH1, dpW, dpB, true, dH2[j]);
            [ForceUnroll]
            for (uint i = 0u; i < kHidden1; ++i)
            {
                dH1[i] += dpH1.d[i];
            }
            reduceRowIntoGrad(localId, waveCount, waveId, isFirstLane, kW2Offset + j, kHidden1, kHidden2, dpW.d,
                              dpB.d);
            if (localId == 0u)
            {
                gWeightGrad[kB2Offset + j] += gWaveReduce[0][kHidden1];
            }
            GroupMemoryBarrierWithGroupSync();
        }

        // Backward: Layer 1 via Slang bwd_diff
        float dX[kInputDim];
        [ForceUnroll]
        for (uint i = 0u; i < kInputDim; ++i)
        {
            dX[i] = 0.0;
        }
        for (uint j = 0u; j < kHidden1; ++j)
        {
            float wRow[kInputDim];
            [ForceUnroll]
            for (uint i = 0u; i < kInputDim; ++i)
            {
                wRow[i] = gWeights[kW1Offset + i * kHidden1 + j];
            }
            DifferentialPair<float[kInputDim]> dpX = diffPair(x);
            DifferentialPair<float[kInputDim]> dpW = diffPair(wRow);
            DifferentialPair<float> dpB = diffPair(gWeights[kB1Offset + j]);
            bwd_diff(neuron16)(dpX, dpW, dpB, true, dH1[j]);
            [ForceUnroll]
            for (uint i = 0u; i < kInputDim; ++i)
            {
                dX[i] += dpX.d[i];
            }
            float paddedW[kHidden1];
            [ForceUnroll]
            for (uint i = 0u; i < kHidden1; ++i)
            {
                paddedW[i] = i < kInputDim ? dpW.d[i] : 0.0;
            }
            reduceRowIntoGrad(localId, waveCount, waveId, isFirstLane, kW1Offset + j, kInputDim, kHidden1, paddedW,
                              dpB.d);
            if (localId == 0u)
            {
                gWeightGrad[kB1Offset + j] += gWaveReduce[0][kInputDim];
            }
            GroupMemoryBarrierWithGroupSync();
        }

        // Backward: bilinear latent sampling via Slang bwd_diff (STE through BC1 quantization).
        if (valid && !freezeLatents)
        {
            for (uint k = 0u; k < layout.latentCount; ++k)
            {
                float3 dSample = float3(dX[k * 3u + 0u], dX[k * 3u + 1u], dX[k * 3u + 2u]);
                DifferentialPair<float3> dp00 = diffPair(c00Arr[k]);
                DifferentialPair<float3> dp10 = diffPair(c10Arr[k]);
                DifferentialPair<float3> dp01 = diffPair(c01Arr[k]);
                DifferentialPair<float3> dp11 = diffPair(c11Arr[k]);
                bwd_diff(bilerp3)(dp00, dp10, dp01, dp11, latFrac[k], dSample);
                uint lw = layout.latentWidth[k];
                uint off = layout.latentFloatOffset[k];
                addLatentGrad(gTrain.latentGrad, off, latX0[k].x, latY0[k].x, lw, dp00.d);
                addLatentGrad(gTrain.latentGrad, off, latX0[k].y, latY0[k].x, lw, dp10.d);
                addLatentGrad(gTrain.latentGrad, off, latX0[k].x, latY0[k].y, lw, dp01.d);
                addLatentGrad(gTrain.latentGrad, off, latX0[k].y, latY0[k].y, lw, dp11.d);
            }
        }
    }

    // Export this workgroup's exact float32 weight gradient sum (no float atomics needed).
    uint outBase = groupId.x * kWeightCount;
    for (uint i = localId; i < kWeightCount; i += kTrainGroupSize)
    {
        gTrain.partialWeightGrads[outBase + i] = gWeightGrad[i];
    }
}

// --- Entry 2: Adam optimizer for MLP weights + FP16 export --------------------------------------

[[vk::push_constant]] ConstantBuffer<TsncAdamWeightsParams> gAdamW;

groupshared float gAdamPack[64];

[shader("compute")]
[numthreads(64, 1, 1)]
void tsncAdamWeightsMain(uint3 id : SV_DispatchThreadID, uint localId : SV_GroupIndex)
{
    uint idx = id.x;
    float w = 0.0;
    if (idx < kWeightCount)
    {
        float gradSum = 0.0;
        for (uint g = 0u; g < gAdamW.batchGroups; ++g)
        {
            gradSum += gAdamW.partialWeightGrads[g * kWeightCount + idx];
        }
        float grad = clamp(gradSum / float(max(gAdamW.totalSamples, 1u)), -10.0, 10.0);

        static const float kBeta1 = 0.9;
        static const float kBeta2 = 0.999;
        static const float kEps = 1e-8;

        float m = kBeta1 * gAdamW.adamM[idx] + (1.0 - kBeta1) * grad;
        float v = kBeta2 * gAdamW.adamV[idx] + (1.0 - kBeta2) * grad * grad;
        gAdamW.adamM[idx] = m;
        gAdamW.adamV[idx] = v;

        float mHat = m / max(1.0 - gAdamW.beta1Pow, 1e-6);
        float vHat = v / max(1.0 - gAdamW.beta2Pow, 1e-6);
        w = gAdamW.weights[idx] - gAdamW.lr * mHat / (sqrt(max(vHat, 0.0)) + kEps);
        w = clamp(w, -16.0, 16.0);
        gAdamW.weights[idx] = w;
    }

    // Pack pairs of FP16 weights via workgroup shared memory (zero subgroup_shuffle dependency).
    gAdamPack[localId] = w;
    GroupMemoryBarrierWithGroupSync();
    if (idx < kWeightCount && (idx & 1u) == 0u)
    {
        gAdamW.weightsFp16[idx >> 1u] = packHalfPair(float2(gAdamPack[localId], gAdamPack[localId + 1u]));
    }
}

// --- Entry 3: Adam optimizer for latent pyramid -------------------------------------------------

[[vk::push_constant]] ConstantBuffer<TsncAdamLatentsParams> gAdamL;

[shader("compute")]
[numthreads(64, 1, 1)]
void tsncAdamLatentsMain(uint3 id : SV_DispatchThreadID)
{
    uint idx = id.x;
    if (idx >= gAdamL.totalFloats)
    {
        return;
    }
    int raw = gAdamL.latentGrad[idx];
    gAdamL.latentGrad[idx] = 0;

    float val = gAdamL.latentFloat[idx];
    if (raw != 0)
    {
        float grad = clamp(float(raw) * gAdamL.invGradScale, -10.0, 10.0);
        static const float kBeta1 = 0.9;
        static const float kBeta2 = 0.999;
        static const float kEps = 1e-8;

        float m = kBeta1 * gAdamL.adamM[idx] + (1.0 - kBeta1) * grad;
        float v = kBeta2 * gAdamL.adamV[idx] + (1.0 - kBeta2) * grad * grad;
        gAdamL.adamM[idx] = m;
        gAdamL.adamV[idx] = v;

        float mHat = m / max(1.0 - gAdamL.beta1Pow, 1e-6);
        float vHat = v / max(1.0 - gAdamL.beta2Pow, 1e-6);
        val = saturate(val - gAdamL.lr * mHat / (sqrt(max(vHat, 0.0)) + kEps));
        gAdamL.latentFloat[idx] = val;
    }
    if (gAdamL.copyToQuantized != 0u)
    {
        gAdamL.latentQuantized[idx] = val;
    }
}

// --- Entry 4: GPU 4x4 BC1 block projection (PCA + least-squares refinement) ---------------------

[[vk::push_constant]] ConstantBuffer<TsncBc1ProjectParams> gBc1;

void buildPalette4(uint c0, uint c1, out float3 pal[4])
{
    pal[0] = decodeRgb565(c0);
    pal[1] = decodeRgb565(c1);
    if (c0 > c1)
    {
        pal[2] = (2.0 * pal[0] + pal[1]) * (1.0 / 3.0);
        pal[3] = (pal[0] + 2.0 * pal[1]) * (1.0 / 3.0);
    }
    else
    {
        // Single-color or degenerate block: only indices 0, 1, 2 are valid in 3-color mode.
        pal[2] = 0.5 * (pal[0] + pal[1]);
        pal[3] = pal[0];
    }
}

[shader("compute")]
[numthreads(8, 8, 1)]
void tsncBc1ProjectMain(uint3 id : SV_DispatchThreadID)
{
    uint blocksX = gBc1.width / 4u;
    uint blocksY = gBc1.height / 4u;
    if (id.x >= blocksX || id.y >= blocksY)
    {
        return;
    }
    float3 pixels[16];
    float3 mean = float3(0.0);
    float3 lo = float3(1.0);
    float3 hi = float3(0.0);
    for (uint ty = 0u; ty < 4u; ++ty)
    {
        for (uint tx = 0u; tx < 4u; ++tx)
        {
            uint px = id.x * 4u + tx;
            uint py = id.y * 4u + ty;
            float3 c = saturate(loadLatent3(gBc1.latentFloat, gBc1.floatOffset, px, py, gBc1.width));
            pixels[ty * 4u + tx] = c;
            mean += c;
            lo = min(lo, c);
            hi = max(hi, c);
        }
    }
    mean *= (1.0 / 16.0);

    // Covariance matrix of the 16 latent colors -> 4-iteration power method for principal axis.
    float cxx = 0.0, cxy = 0.0, cxz = 0.0, cyy = 0.0, cyz = 0.0, czz = 0.0;
    for (uint i = 0u; i < 16u; ++i)
    {
        float3 d = pixels[i] - mean;
        cxx += d.x * d.x;
        cxy += d.x * d.y;
        cxz += d.x * d.z;
        cyy += d.y * d.y;
        cyz += d.y * d.z;
        czz += d.z * d.z;
    }
    float3 axis = hi - lo;
    if (dot(axis, axis) < 1e-8)
    {
        axis = float3(1.0, 1.0, 1.0);
    }
    for (uint iter = 0u; iter < 4u; ++iter)
    {
        float3 nextAxis = float3(cxx * axis.x + cxy * axis.y + cxz * axis.z,
                                 cxy * axis.x + cyy * axis.y + cyz * axis.z,
                                 cxz * axis.x + cyz * axis.y + czz * axis.z);
        float len2 = dot(nextAxis, nextAxis);
        if (len2 > 1e-12)
        {
            axis = nextAxis * rsqrt(len2);
        }
    }

    float minProj = 1e30;
    float maxProj = -1e30;
    float3 ep0 = hi;
    float3 ep1 = lo;
    for (uint i = 0u; i < 16u; ++i)
    {
        float p = dot(pixels[i] - mean, axis);
        if (p < minProj)
        {
            minProj = p;
            ep1 = pixels[i];
        }
        if (p > maxProj)
        {
            maxProj = p;
            ep0 = pixels[i];
        }
    }

    uint c0 = encodeRgb565(ep0);
    uint c1 = encodeRgb565(ep1);
    if (c0 < c1)
    {
        uint tmp = c0;
        c0 = c1;
        c1 = tmp;
    }

    // Select indices + 1 pass of least-squares endpoint refinement in 4-color mode.
    float3 pal[4];
    uint indices = 0u;
    for (uint pass = 0u; pass < 2u; ++pass)
    {
        buildPalette4(c0, c1, pal);
        indices = 0u;
        bool fourColor = c0 > c1;
        uint paletteCount = fourColor ? 4u : 3u;
        float aa = 0.0, ab = 0.0, bb = 0.0;
        float3 ax = float3(0.0), bx = float3(0.0);
        for (uint i = 0u; i < 16u; ++i)
        {
            uint best = 0u;
            float bestErr = 1e30;
            for (uint k = 0u; k < paletteCount; ++k)
            {
                float3 diff = pixels[i] - pal[k];
                float err = dot(diff, diff);
                if (err < bestErr)
                {
                    bestErr = err;
                    best = k;
                }
            }
            if (c0 == c1)
            {
                best = 0u;
            }
            indices |= (best << (i * 2u));

            // Weights for least-squares solve of (ep0, ep1): alpha * ep0 + beta * ep1 ~= pixels[i].
            float alpha = best == 0u ? 1.0 : (best == 1u ? 0.0 : (best == 2u ? (2.0 / 3.0) : (1.0 / 3.0)));
            float beta = 1.0 - alpha;
            aa += alpha * alpha;
            ab += alpha * beta;
            bb += beta * beta;
            ax += alpha * pixels[i];
            bx += beta * pixels[i];
        }
        if (pass == 0u && fourColor)
        {
            float det = aa * bb - ab * ab;
            if (det > 1e-5)
            {
                float invDet = 1.0 / det;
                float3 ref0 = saturate((bb * ax - ab * bx) * invDet);
                float3 ref1 = saturate((aa * bx - ab * ax) * invDet);
                uint rc0 = encodeRgb565(ref0);
                uint rc1 = encodeRgb565(ref1);
                if (rc0 < rc1)
                {
                    uint tmp = rc0;
                    rc0 = rc1;
                    rc1 = tmp;
                }
                if (rc0 > rc1)
                {
                    c0 = rc0;
                    c1 = rc1;
                }
            }
        }
    }

    // Write valid 64-bit hardware BC1 block and exact decompressed colors for STE training.
    uint blockIndex = gBc1.blockOffset + id.y * blocksX + id.x;
    gBc1.bc1Blocks[blockIndex] = uint2(c0 | (c1 << 16u), indices);

    buildPalette4(c0, c1, pal);
    for (uint ty = 0u; ty < 4u; ++ty)
    {
        for (uint tx = 0u; tx < 4u; ++tx)
        {
            uint i = ty * 4u + tx;
            uint code = (indices >> (i * 2u)) & 3u;
            float3 q = pal[code];
            uint px = id.x * 4u + tx;
            uint py = id.y * 4u + ty;
            uint outIdx = gBc1.floatOffset + (py * gBc1.width + px) * 3u;
            gBc1.latentQuantized[outIdx + 0u] = q.x;
            gBc1.latentQuantized[outIdx + 1u] = q.y;
            gBc1.latentQuantized[outIdx + 2u] = q.z;
        }
    }
}
