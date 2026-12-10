// SPDX-License-Identifier: Apache-2.0
// World-space radiance cache (docs/rendering.md §5.1, Charter §10.1(a)): the indirect diffuse
// reflected radiance of world-stable cells, keyed by level of detail and normal axis, in an
// open-addressed table of kCacheSlots slots. Training paths (shaders/cache.slang) add to a staging
// buffer that cache_resolve folds into the table; ReSTIR GI and specular rays terminate in it.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/random.slang";

static const float kCacheCellSize = 0.025; // Level-0 cell edge, meters.
static const float kCacheLodDistance = 4.0; // Level L covers distances from 4 m * 2^L.
static const uint kCacheMaxLevel = 7;
static const uint kCacheProbeWindow = 8;
static const uint kCacheMaxSamples = 32;
static const uint kCacheEvictFrames = 64;
// Staging sums are exposed radiance (nits times exposure) in 16.16 fixed point; one deposit is
// clamped to kCacheMaxExposed per channel so that sums stay far from 2^32.
static const float kCacheFixedScale = 65536.0;
static const float kCacheMaxExposed = 64.0;

struct CacheKey
{
    uint fingerprint; // Never 0, which marks an empty slot.
    uint slot;        // First slot of the probe window.
};

// 0-5: the dominant axis of `n` and its sign.
uint normalAxis(float3 n)
{
    float3 a = abs(n);
    if (a.x >= a.y && a.x >= a.z)
    {
        return n.x < 0.0 ? 1 : 0;
    }
    if (a.y >= a.z)
    {
        return n.y < 0.0 ? 3 : 2;
    }
    return n.z < 0.0 ? 5 : 4;
}

// The key of camera-relative point `p` with geometric normal `n` (facing the ray that found it).
CacheKey cacheKey(FrameConstants* frame, float3 p, float3 n)
{
    float distance = max(length(p), 1e-6);
    uint level = uint(clamp(floor(log2(distance / kCacheLodDistance)), 0.0, float(kCacheMaxLevel)));
    int3 camera = int3(frame.cacheCellX, frame.cacheCellY, frame.cacheCellZ);
    int3 cell = (camera + int3(floor((p + frame.cacheRemainder) / kCacheCellSize))) >> level;
    uint tag = level | (normalAxis(n) << 3);
    CacheKey k;
    k.fingerprint = max(pcgHash(uint(cell.x) ^ pcgHash(uint(cell.y) ^ pcgHash(uint(cell.z) ^ pcgHash(tag)))), 1u);
    // An independent second hash places the probe window.
    k.slot = pcgHash(uint(cell.z) + pcgHash(uint(cell.x) + pcgHash(uint(cell.y) + pcgHash(tag ^ 0x68E31DA4u))));
    return k;
}

uint cacheIndex(CacheKey k, uint probe)
{
    return (k.slot + probe) & (kCacheSlots - 1);
}

// GLSL.std.450 PackHalf2x16 / UnpackHalf2x16: unlike f32tof16, they need no Float16 or Int16
// capability, which the device does not enable.
uint packHalfPair(float2 v)
{
    return spirv_asm { result:$$uint = OpExtInst glsl450 PackHalf2x16 $v };
}

float2 unpackHalfPair(uint v)
{
    return spirv_asm { result:$$float2 = OpExtInst glsl450 UnpackHalf2x16 $v };
}

float3 slotRadiance(CacheSlot s)
{
    return float3(unpackHalfPair(s.radianceRG), unpackHalfPair(s.radianceB).x);
}

uint slotCount(CacheSlot s)
{
    return s.radianceB >> 16;
}

// The cached indirect diffuse radiance at (p, n), if a trained entry exists. Marks it used.
bool cacheLookup(FrameConstants* frame, float3 p, float3 n, out float3 radiance)
{
    CacheKey k = cacheKey(frame, p, n);
    // The whole window is scanned: eviction leaves holes, so an empty slot ends nothing.
    for (uint i = 0; i < kCacheProbeWindow; ++i)
    {
        uint index = cacheIndex(k, i);
        CacheSlot s = frame.radianceCache[index];
        if (s.fingerprint == k.fingerprint && slotCount(s) > 0)
        {
            frame.radianceCache[index].lastUsed = frame.frameIndex;
            radiance = slotRadiance(s);
            return true;
        }
    }
    radiance = float3(0.0);
    return false;
}

// Adds one training estimate of the indirect diffuse radiance at (p, n), claiming a slot for a new
// key. Dropped when the probe window is full.
void cacheDeposit(FrameConstants* frame, CacheStaging* staging, float3 p, float3 n, float3 radiance)
{
    if (!all(isfinite(radiance)))
    {
        return;
    }
    CacheKey k = cacheKey(frame, p, n);
    for (uint i = 0; i < kCacheProbeWindow; ++i)
    {
        uint index = cacheIndex(k, i);
        uint previous;
        InterlockedCompareExchange(frame.radianceCache[index].fingerprint, 0u, k.fingerprint, previous);
        if (previous != 0u && previous != k.fingerprint)
        {
            continue;
        }
        uint3 fixed = uint3(clamp(radiance * frame.exposure, 0.0, kCacheMaxExposed) * kCacheFixedScale + 0.5);
        InterlockedAdd(staging[index].red, fixed.x);
        InterlockedAdd(staging[index].green, fixed.y);
        InterlockedAdd(staging[index].blue, fixed.z);
        InterlockedAdd(staging[index].count, 1u);
        return;
    }
}
