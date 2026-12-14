// SPDX-License-Identifier: Apache-2.0
// Auto-exposure histogram (docs/rendering.md §11): the center-weighted EV100 distribution of the
// native linear Rec.2020 radiance before the DRT. The CPU trims and averages it
// (engine/renderer/src/exposure.cpp) after the frames-in-flight readback latency.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/passes.slang";
import "kagami/shader_lib/scene.slang";

[[vk::push_constant]] ConstantBuffer<ExposureParams> gExposure;

static const uint kTile = 16;
// The native radiance is RGBA32F, 16 B per pixel: reading all of it made this pass bound by
// memory bandwidth on integrated GPUs (#79). Each thread meters one pixel of a kSparse x kSparse
// block, at an offset that visits every pixel of the block over kSparse² frames.
static const uint kSparse = 4;
// Reflected-light meter calibration K (ISO 2720): EV100 = log2(L * 100 / K).
static const float kMeterCalibration = 12.5;
// Weight of a corner pixel relative to the center; the weight falls off with the squared
// distance from the center. Counts are 1/16 fixed point.
static const float kCornerWeight = 0.25;
static const float kWeightScale = 16.0;

groupshared uint gBins[kExposureBins];

[shader("compute")]
[numthreads(kTile, kTile, 1)]
void histogramMain(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
    FrameConstants* frame = gExposure.frame;
    uint phase = frame.frameIndex % (kSparse * kSparse);
    // Alternates rows and columns so consecutive frames sample far-apart offsets.
    uint2 offset = uint2((phase * 3u) % kSparse, phase / kSparse);
    uint2 pixel = id.xy * kSparse + offset;
    if (index < kExposureBins)
    {
        gBins[index] = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    if (all(pixel < frame.nativeExtent))
    {
        float3 radiance = gStorageTextures[gExposure.radiance][pixel].rgb;
        float luminance = dot(radiance, float3(0.2627, 0.6780, 0.0593));
        // Black and NaN fall into the lowest bin, which the trimmed mean discards first.
        float ev = luminance > 0.0 ? log2(luminance * 100.0 / kMeterCalibration) : kExposureMinEv;
        float t = saturate((ev - kExposureMinEv) / (kExposureMaxEv - kExposureMinEv));
        uint bin = min(uint(t * float(kExposureBins)), kExposureBins - 1);
        float2 ndc = (float2(pixel) + 0.5) / float2(frame.nativeExtent) * 2.0 - 1.0;
        float weight = lerp(1.0, kCornerWeight, 0.5 * dot(ndc, ndc));
        InterlockedAdd(gBins[bin], uint(weight * kWeightScale + 0.5));
    }
    GroupMemoryBarrierWithGroupSync();
    if (index < kExposureBins && gBins[index] != 0)
    {
        uint unused;
        InterlockedAdd(gExposure.histogram[index], gBins[index], unused);
    }
}
