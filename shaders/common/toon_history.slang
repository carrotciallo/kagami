// SPDX-License-Identifier: Apache-2.0
// The surfaces that the key-light history of toon.slang (docs/rendering.md §4.6) follows from frame to frame, and
// its taps on them.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";
import "common/light_samples.slang"; // packOctahedral

static const float kPlaneThreshold = 0.01;   // |n_prev · (p − p_prev)| < 0.01 · depth
static const float kCosNormal = 0.906307787; // cos 25°

struct HistorySurface
{
    float3 position; // Camera-relative, current camera.
    float3 normal;
    uint instance; // kInvalidInstance: no surface.
};

HistorySurface currentSurface(GBufferSlots gbuffer, uint2 pixel)
{
    HistorySurface s;
    s.position = gStorageTextures[gbuffer.position][pixel].xyz;
    s.normal = gStorageTextures[gbuffer.normal][pixel].xyz;
    s.instance = gStorageTexturesUint[gbuffer.visibility][pixel].x;
    return s;
}

// The surface the previous frame wrote at `pixel`, rebased to the current camera.
HistorySurface previousSurface(FrameConstants* frame, ToonSurface* surfaces, uint2 pixel)
{
    ToonSurface packed = surfaces[pixel.y * frame.prevInternalExtent.x + pixel.x];
    HistorySurface s;
    s.position = packed.position + frame.prevOriginDelta;
    s.normal = unpackOctahedral(packed.normal);
    s.instance = packed.instance;
    return s;
}

bool sameSurface(FrameConstants* frame, HistorySurface current, HistorySurface previous)
{
    return previous.instance == current.instance &&
           abs(dot(previous.normal, current.position - previous.position)) <
               kPlaneThreshold * footprintDistance(frame, current.position) &&
           dot(previous.normal, current.normal) > kCosNormal;
}

// Where `s` was in the previous frame, relative to the current camera, if its instance moves as a rigid body. Without
// this, what came towards the camera by more than kPlaneThreshold per frame had no history at all.
HistorySurface beforeMotion(FrameConstants* frame, HistorySurface s)
{
    InstanceRecord record = frame.instances[s.instance];
    if ((record.flags & kInstanceMoving) != 0)
    {
        float3x4 now = record.objectToWorld;
        float3x3 toObject = transpose(record.normalToWorld);
        float3 local = mul(toObject, s.position - float3(now[0][3], now[1][3], now[2][3]));
        s.position = transformPoint(record.prevObjectToWorld, local);
        s.normal = normalize(mul(float3x3(record.prevObjectToWorld), mul(toObject, s.normal)));
    }
    return s;
}

// Bilinear history taps around a point of the previous frame, those of the same surface alone; their weights are
// renormalized. `count` is 0 without history.
struct HistoryTaps
{
    uint2 pixel[4];
    float weight[4];
    uint count;
    float coverage; // Bilinear weight of the valid taps before renormalization.
};

// `previous`: continuous pixel coordinates.
HistoryTaps historyTaps(FrameConstants* frame, ToonSurface* surfaces, HistorySurface current, float2 previous)
{
    HistoryTaps t;
    t.count = 0;
    t.coverage = 0.0;
    HistorySurface before = beforeMotion(frame, current);
    int2 base = int2(floor(previous - 0.5));
    float2 f = previous - 0.5 - float2(base);
    for (uint i = 0; i < 4; ++i)
    {
        int2 q = base + int2(i & 1, i >> 1);
        float w = ((i & 1) != 0 ? f.x : 1.0 - f.x) * ((i >> 1) != 0 ? f.y : 1.0 - f.y);
        t.pixel[i] = uint2(max(q, int2(0)));
        t.weight[i] = 0.0;
        if (any(q < 0) || any(q >= int2(frame.prevInternalExtent)) || w <= 0.0 ||
            !sameSurface(frame, before, previousSurface(frame, surfaces, uint2(q))))
        {
            continue;
        }
        t.weight[i] = w;
        t.coverage += w;
        ++t.count;
    }
    for (uint i = 0; i < 4; ++i)
    {
        t.weight[i] = t.count > 0 ? t.weight[i] / t.coverage : 0.0;
    }
    return t;
}

float4 fetchTaps(uint texture, HistoryTaps t)
{
    float4 sum = float4(0.0);
    for (uint i = 0; i < 4; ++i)
    {
        if (t.weight[i] > 0.0)
        {
            sum += gStorageTextures[texture][t.pixel[i]] * t.weight[i];
        }
    }
    return sum;
}
