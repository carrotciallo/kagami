// SPDX-License-Identifier: Apache-2.0
// Resource access for the FSR 3.1 upscaler (docs/rendering.md §7.4). The passes are AMD's own
// headers, fetched unmodified (cmake/KagamiDependencies.cmake) and compiled as Slang; they reach
// every constant and texture through the functions below, which replace the SDK's
// ffx_fsr3upscaler_callbacks_hlsl.h.
//
// Included textually, before the SDK headers, because those are not modules.
//
// Conventions that differ from the SDK's defaults:
//   - Colours enter pre-exposed, so Exposure() is 1 and histories are rescaled with
//     DeltaPreExposure(). Stored unexposed, a history in half floats would overflow at 65504 nits.
//   - Depth is 1 / view z, from the G-buffer: reversed and infinite, 0 for the sky.
//   - The SDK's jitter is the offset of a scene point in the raster: the negated engine jitter.

#pragma once

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";

#define FFX_GPU 1
#define FFX_HLSL 1
#define FFX_HLSL_SM 60
#define FFX_HALF 0
#define FFX_SPD_NO_WAVE_OPERATIONS 1
#define __XBATG_EXTRA_16_BIT_OPTIMISATION 0
#define FFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE 2 // Approximation.
#define FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE 0 // Reference, without a lookup table.
#define FFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF 0
#define FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT 1
#define FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS 1
#define FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS 0
#define FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH 1
#define FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING 0

#include "ffx_core.h"

[[vk::push_constant]] ConstantBuffer<Fsr3Params> gParams;

// --- Constants -----------------------------------------------------------------------------------

int2 RenderSize() { return int2(gParams.frame.extent); }
int2 PreviousFrameRenderSize() { return int2(gParams.frame.prevInternalExtent); }
int2 MaxRenderSize() { return int2(gParams.allocatedExtent); }
int2 UpscaleSize() { return int2(gParams.frame.nativeExtent); }
int2 PreviousFrameUpscaleSize() { return UpscaleSize(); } // Another size restarts the history.
float2 Jitter() { return -gParams.frame.jitter; }
float2 PreviousFrameJitter() { return -gParams.frame.prevJitter; }
float2 DownscaleFactor() { return float2(RenderSize()) / float2(UpscaleSize()); }
// (c, e) of view z = e / (depth - c): the SDK's reversed infinite projection with a near plane of 1.
float4 DeviceToViewSpaceTransformFactors() { return float4(-1.1920929e-7, 1.0, 0.0, 0.0); }
float ViewSpaceToMetersFactor() { return 1.0; }
float JitterSequenceLength() { return gParams.jitterPhases; }
float DeltaTime() { return 0.0; } // Smooths the automatic exposure, which is unused.
float DeltaPreExposure() { return gParams.frame.exposureRatio; }
float Exposure() { return 1.0; }
float FrameIndex() { return float(gParams.historyValid); } // The passes only test for frame 0.
// The SDK's defaults.
float VelocityFactor() { return 1.0; }
float AccumulationAddedPerFrame() { return 1.0 / 3.0; }
float MinDisocclusionAccumulation() { return -1.0 / 3.0; }

// --- Textures ------------------------------------------------------------------------------------

bool inside(int2 p, int2 size)
{
    return all(p >= 0) && all(p < size);
}

// Reads outside the frame return 0, as in Direct3D.
float4 loadInternal(uint slot, int2 p)
{
    return inside(p, RenderSize()) ? gStorageTextures[slot][p] : float4(0.0);
}

float4 sampleClamped(uint slot, float2 uv)
{
    uint2 size;
    gSampledTextures[slot].GetDimensions(size.x, size.y);
    float2 border = 0.5 / float2(size);
    return gSampledTextures[slot].SampleLevel(
        gSamplers[gParams.frame.linearSampler], clamp(uv, border, 1.0 - border), 0.0);
}

float4 sampleHistory(uint slot, float2 uv)
{
    return gParams.historyValid != 0 ? sampleClamped(slot, uv) : float4(0.0);
}

float3 LoadInputColor(int2 p)
{
    return min(loadInternal(gParams.radiance, p).rgb * gParams.frame.exposure, float3(6e4));
}

float LoadInputDepth(int2 p)
{
    float4 position = loadInternal(gParams.position, p);
    if (position.w <= 0.0)
    {
        return 0.0;
    }
    float depth = orthographic(gParams.frame) ? position.w
                                              : mul(gParams.frame.viewProjection, float4(position.xyz, 1.0)).w;
    return 1.0 / max(depth, 1e-3);
}

// Previous minus current position, in uv.
float2 LoadInputMotionVector(int2 p)
{
    float2 size = float2(RenderSize());
    if (loadInternal(gParams.position, p).w > 0.0)
    {
        return loadInternal(gParams.motion, p).xy / size;
    }
    // Sky: reproject the view direction (a point at infinity).
    float2 raster = float2(p) + 0.5;
    float4 clip = previousSkyClip(gParams.frame, raster);
    if (clip.w <= 0.0)
    {
        return float2(-1e3);
    }
    return clip.xy / clip.w * 0.5 + 0.5 - (raster + gParams.frame.jitter) / size;
}

float LoadReactiveMask(int2 p) { return loadInternal(gParams.reactive, p).r; }
int2 GetTransparencyAndCompositionMaskResourceDimensions() { return MaxRenderSize(); }
float SampleTransparencyAndCompositionMask(float2 uv) { return 0.0; } // No such mask.

float2 LoadDilatedMotionVector(int2 p) { return loadInternal(gParams.dilatedMotion, p).xy; }
void StoreDilatedMotionVector(int2 p, float2 v) { gStorageTextures[gParams.dilatedMotion][p] = float4(v, 0.0, 0.0); }
float LoadDilatedDepth(int2 p) { return loadInternal(gParams.dilatedDepth, p).r; }
void StoreDilatedDepth(int2 p, float v) { gStorageTextures[gParams.dilatedDepth][p] = float4(v); }

// The nearest depth that this frame's surfaces had in the previous frame, as float bits.
uint reconstructedIndex(int2 p) { return uint(p.y) * gParams.frame.extent.x + uint(p.x); }
float LoadReconstructedPrevDepth(int2 p) { return asfloat(gParams.reconstructedDepth[reconstructedIndex(p)]); }
void StoreReconstructedDepth(int2 p, float v)
{
    InterlockedMax(gParams.reconstructedDepth[reconstructedIndex(p)], asuint(v));
}

float LoadFarthestDepth(int2 p) { return loadInternal(gParams.farthestDepth, p).r; }
void StoreFarthestDepth(int2 p, float v) { gStorageTextures[gParams.farthestDepth][p] = float4(v); }
int2 GetFarthestDepthMip1ResourceDimensions() { return max(MaxRenderSize() / 2, int2(1)); }
float SampleFarthestDepthMip1(float2 uv) { return sampleClamped(gParams.farthestDepthHalf, uv).r; }
void StoreFarthestDepthMip1(int2 p, float v)
{
    if (inside(p, GetFarthestDepthMip1ResourceDimensions()))
    {
        gStorageTextures[gParams.farthestDepthHalf][p] = float4(v);
    }
}

float LoadCurrentLuma(int2 p) { return gSampledTextures[gParams.luma].Load(int3(p, 0)).r; }
float SampleCurrentLuma(float2 uv) { return sampleClamped(gParams.luma, uv).r; }
void StoreCurrentLuma(int2 p, float v) { gStorageTextures[gParams.lumaOut][p] = float4(v); }
float LoadPreviousLuma(int2 p)
{
    return gParams.historyValid != 0 ? gSampledTextures[gParams.previousLuma].Load(int3(p, 0)).r : 0.0;
}

// Levels of the shading-change pyramid, half resolution and down: one texture each.
int2 GetSPDMipDimensions(uint level) { return max(MaxRenderSize() >> int(level + 1), int2(1)); }
float2 SampleSPDMipLevel(float2 uv, uint level) { return sampleClamped(gParams.shadingPyramid[level], uv).xy; }
void StorePyramid(int2 p, float2 v, uint level)
{
    if (inside(p, GetSPDMipDimensions(level)))
    {
        gStorageTextures[gParams.shadingPyramid[level]][p] = float4(v, 0.0, 0.0);
    }
}
float SampleShadingChange(float2 uv) { return sampleClamped(gParams.shadingChange, uv).r; }
void StoreShadingChange(int2 p, float v) { gStorageTextures[gParams.shadingChange][p] = float4(v); }

float SampleAccumulation(float2 uv) { return sampleHistory(gParams.accumulationIn, uv).r; }
void StoreAccumulation(int2 p, float v) { gStorageTextures[gParams.accumulationOut][p] = float4(v); }
float4 SampleDilatedReactiveMasks(float2 uv) { return sampleClamped(gParams.dilatedReactive, uv); }
void StoreDilatedReactiveMasks(int2 p, float4 v) { gStorageTextures[gParams.dilatedReactive][p] = v; }

// Thin features found this frame, at the native extent; fsr3Clear zeroes them.
float LoadRwNewLocks(int2 p) { return gStorageTextures[gParams.newLocks][p].r; }
void StoreNewLocks(int2 p, float v)
{
    if (inside(p, UpscaleSize()))
    {
        gStorageTextures[gParams.newLocks][p] = float4(v);
    }
}

float4 SampleLumaHistory(float2 uv) { return sampleHistory(gParams.lumaHistoryIn, uv); }
void StoreLumaHistory(int2 p, float4 v) { gStorageTextures[gParams.lumaHistoryOut][p] = v; }
float SampleLumaInstability(float2 uv) { return sampleClamped(gParams.lumaInstability, uv).r; }
void StoreLumaInstability(int2 p, float v) { gStorageTextures[gParams.lumaInstability][p] = float4(v); }

float4 LoadHistory(int2 p) { return gSampledTextures[gParams.historyIn].Load(int3(p, 0)); }
void StoreInternalColorAndWeight(int2 p, float4 v) { gStorageTextures[gParams.historyOut][p] = min(v, float4(6e4)); }
void StoreUpscaledOutput(int2 p, float3 v)
{
    gStorageTextures[gParams.output][p] = float4(v / gParams.frame.exposure, 1.0);
}

float SampleLanczos2Weight(float x) { return 0.0; } // The unused lookup table.

// --- Pyramids (ffx_spd.h) ------------------------------------------------------------------------
// They stop above level 5, where the SDK's downsampler would need its global counter, its coherent
// middle level and the automatic exposure.

uint MipCount() { return KAGAMI_FSR3_LEVELS; }
uint NumWorkGroups() { return 0; }
uint2 WorkGroupOffset() { return uint2(0); }
float2 RWLoadPyramid(int2 p, uint level) { return float2(0.0); }
void SPD_IncreaseAtomicCounter(inout uint counter) {}
void SPD_ResetAtomicCounter() {}
float4 LoadFrameInfo() { return float4(0.0); }
void StoreFrameInfo(float4 v) {}
