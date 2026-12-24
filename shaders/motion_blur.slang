// SPDX-License-Identifier: Apache-2.0
// Camera motion blur (docs/rendering.md §11): a gather over the native radiance along tile-max
// velocities (McGuire et al. 2012).
//   motionPrepareMain: per native pixel, the blur vector: the motion of the internal pixel under
//                      it (the sky reprojects its view direction) times shutterAngle / 2pi, in
//                      native pixels and at most kMaxBlur long, with the inverse view distance.
//   motionTilesMain:   per tile of kMotionBlurTile pixels squared (one workgroup), the longest blur
//                      vector.
//   motionBlurMain:    the mean of kSamples dithered samples along the longest vector of the 3x3
//                      tiles around the pixel, centered on it. Each sample stands for a moment of
//                      the exposure: it shows the sample's color where the sample is in front of
//                      the pixel and its motion sweeps over it, or behind it and the pixel's
//                      motion uncovers it, and the pixel's own color otherwise. For moving objects
//                      over a still background this is a box filter along the motion, which keeps
//                      the energy. Written to a separate target, since it reads its neighbors.
//   motionResolveMain: copies that result back. Both skip a pixel whose neighborhood moves less
//                      than half a pixel, so a static scene is unchanged and costs little.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";
import "common/post.slang";

[[vk::push_constant]] ConstantBuffer<MotionBlurParams> gParams;

// Blur vector length: half of it on each side.
static const float kMaxBlur = 2.0 * float(kMotionBlurTile);
static const int kSamples = 8;
static const float kSoftDepth = 0.05; // Relative depth within which two surfaces count as level.

[shader("compute")]
[numthreads(8, 8, 1)]
void motionPrepareMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.nativeExtent))
    {
        return;
    }
    float2 toInternal = float2(frame.extent) / float2(frame.nativeExtent);
    float2 q = (float2(id.xy) + 0.5) * toInternal;
    uint2 internal = min(uint2(q), frame.extent - 1);
    float4 position = gStorageTextures[gParams.position][internal];
    float2 motion;
    if (position.w > 0.0)
    {
        motion = gStorageTextures[gParams.motion][internal].xy;
    }
    else
    {
        // Sky: reproject the view direction (a point at infinity), as taau does.
        float4 clip = mul(frame.prevViewProjection, float4(cameraRay(frame, q - frame.jitter), 0.0));
        motion = clip.w > 0.0 ? (clip.xy / clip.w * 0.5 + 0.5) * float2(frame.extent) - q : float2(0.0);
    }
    float2 blur = motion / toInternal * gParams.shutter;
    float len = length(blur);
    blur = len > kMaxBlur ? blur * (kMaxBlur / len) : blur;
    float inverseDistance = position.w > 0.0 ? 1.0 / position.w : 0.0;
    gStorageTextures[gParams.velocity][id.xy] = float4(blur, inverseDistance, 0.0);
}

groupshared float2 gLongest[kMotionBlurTile * kMotionBlurTile];

[shader("compute")]
[numthreads(kMotionBlurTile, kMotionBlurTile, 1)]
void motionTilesMain(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    FrameConstants* frame = gParams.frame;
    uint2 p = group.xy * kMotionBlurTile + local.xy;
    gLongest[index] = all(p < frame.nativeExtent) ? gStorageTextures[gParams.velocity][p].xy : float2(0.0);
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 256; stride > 0; stride >>= 1)
    {
        if (index < stride && index + stride < kMotionBlurTile * kMotionBlurTile)
        {
            float2 a = gLongest[index];
            float2 b = gLongest[index + stride];
            gLongest[index] = dot(b, b) > dot(a, a) ? b : a;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (index == 0)
    {
        gStorageTextures[gParams.tiles][group.xy] = float4(gLongest[0], 0.0, 0.0);
    }
}

// The longest blur vector of the 3x3 tiles around native pixel `p`.
float2 dominantAt(uint2 p, uint2 native)
{
    uint2 tiles = (native + kMotionBlurTile - 1) / kMotionBlurTile;
    float2 dominant = float2(0.0);
    for (uint i = 0; i < 9; ++i)
    {
        int2 tile = int2(p / kMotionBlurTile) + int2(int(i % 3) - 1, int(i / 3) - 1);
        float2 v = loadClamped(gParams.tiles, tile, tiles).xy;
        dominant = dot(v, v) > dot(dominant, dominant) ? v : dominant;
    }
    return dominant;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void motionBlurMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    uint2 native = frame.nativeExtent;
    if (any(id.xy >= native))
    {
        return;
    }
    float2 dominant = dominantAt(id.xy, native);
    if (length(dominant) < 0.5)
    {
        return;
    }
    float4 x = gStorageTextures[gParams.velocity][id.xy];
    float4 center = gStorageTextures[gParams.radiance][id.xy];
    float halfX = 0.5 * length(x.xy);
    // Interleaved gradient noise: a per-pixel offset of the sample positions trades banding for
    // fine noise, which TAAU does not see (this runs after it).
    float dither = frac(52.9829189 * frac(dot(float2(id.xy), float2(0.06711056, 0.00583715)))) - 0.5;
    float3 sum = float3(0.0);
    for (int i = 0; i < kSamples; ++i)
    {
        float t = (float(i) + 0.5 + dither) / float(kSamples) - 0.5; // In (-0.5, 0.5).
        float2 offset = dominant * t;
        int2 p = clamp(int2(round(float2(id.xy) + offset)), int2(0), int2(native) - 1);
        float d = length(float2(p - int2(id.xy)));
        float4 y = gStorageTextures[gParams.velocity][p];
        // Distances compared through their inverses (0 for the sky): y is in front of the pixel,
        // or level with it, when its distance is at most (1 + kSoftDepth) times the pixel's.
        bool front = y.z * (1.0 + kSoftDepth) >= x.z;
        bool behind = x.z * (1.0 + kSoftDepth) >= y.z;
        bool covers = front && d <= 0.5 * length(y.xy) + 0.5; // Its motion sweeps over the pixel.
        bool reveals = behind && d <= halfX + 0.5; // The pixel's motion uncovers it.
        sum += covers || reveals ? gStorageTextures[gParams.radiance][p].rgb : center.rgb;
    }
    gStorageTextures[gParams.blurred][id.xy] = float4(sum / float(kSamples), center.a);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void motionResolveMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.nativeExtent) || length(dominantAt(id.xy, frame.nativeExtent)) < 0.5)
    {
        return;
    }
    gStorageTextures[gParams.radiance][id.xy] = gStorageTextures[gParams.blurred][id.xy];
}
