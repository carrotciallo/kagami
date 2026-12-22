// SPDX-License-Identifier: Apache-2.0
// World-space radiance cache (docs/rendering.md §5.1, Charter §10.1(a)): the indirect diffuse
// reflected radiance of world-stable cells, keyed by level of detail and normal axis, in an
// open-addressed table of kCacheSlots slots. Training paths (shaders/cache.slang) and GI paths
// that miss the table (common/path.slang) add to a staging buffer that cache_resolve folds into it; GI
// and specular rays terminate in it.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/random.slang";

static const float kCacheCellSize = 0.025; // Level-0 cell edge, meters.
static const float kCacheLodDistance = 4.0; // Level L covers distances from 4 m * 2^L.
static const uint kCacheMaxLevel = 7;
static const uint kCacheProbeWindow = 8;
static const uint kCacheMaxSamples = 32;
static const uint kCacheEvictFrames = 64;
// A new cell whose probe window is full takes the window's slot unused for longest, if no frame
// used it for this long.
static const uint kCacheStealFrames = 2;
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

uint cacheBaseLevel(float3 p)
{
    float distance = max(length(p), 1e-6);
    return uint(clamp(floor(log2(distance / kCacheLodDistance)), 0.0, float(kCacheMaxLevel)));
}

// The key of camera-relative point `p` with geometric normal `n` at explicit LOD `level`.
// Cells are addressed modulo 2^32 (docs/rendering.md §5.1): the CPU passes the camera's level-0
// cell reduced to 32 bits, and the wrapping add and logical shift give the level-L cell modulo
// 2^(32 - L) at any camera position, without a seam where the signed value would wrap.
CacheKey cacheKeyAtLevel(FrameConstants* frame, float3 p, float3 n, uint level)
{
    uint3 camera = uint3(int3(frame.cacheCellX, frame.cacheCellY, frame.cacheCellZ));
    uint3 cell = (camera + uint3(int3(floor((p + frame.cacheRemainder) / kCacheCellSize)))) >> level;
    uint tag = level | (normalAxis(n) << 3);
    CacheKey k;
    k.fingerprint = max(pcgHash(cell.x ^ pcgHash(cell.y ^ pcgHash(cell.z ^ pcgHash(tag)))), 1u);
    // An independent second hash places the probe window.
    k.slot = pcgHash(cell.z + pcgHash(cell.x + pcgHash(cell.y + pcgHash(tag ^ 0x68E31DA4u))));
    return k;
}

uint cacheIndex(CacheKey k, uint probe)
{
    return (k.slot + probe) & (kCacheSlots - 1);
}

float3 slotRadiance(CacheSlot s)
{
    return float3(unpackHalfPair(s.radianceRG), unpackHalfPair(s.radianceB).x);
}

uint slotCount(CacheSlot s)
{
    return s.radianceB >> 16;
}

bool cacheLookupKey(FrameConstants* frame, CacheKey k, out float3 radiance)
{
    // The whole window is scanned: eviction leaves holes, so an empty slot ends nothing.
    for (uint i = 0; i < kCacheProbeWindow; ++i)
    {
        uint index = cacheIndex(k, i);
        CacheSlot s = frame.radianceCache[index];
        if (s.fingerprint == k.fingerprint && slotCount(s) > 0)
        {
            // Most lookups hit a slot already marked this frame: skip the store (0.07 ms in gi_trace).
            if (s.lastUsed != frame.frameIndex)
            {
                frame.radianceCache[index].lastUsed = frame.frameIndex;
            }
            radiance = slotRadiance(s);
            return true;
        }
    }
    radiance = float3(0.0);
    return false;
}

// The cached indirect diffuse radiance at (p, n): prefers fine LOD L (preserves thin-wall
// boundaries), falling back to 2x coarser LOD min(L + 1, 7) on sparse misses.
bool cacheLookup(FrameConstants* frame, float3 p, float3 n, out float3 radiance)
{
    uint fineLevel = cacheBaseLevel(p);
    if (cacheLookupKey(frame, cacheKeyAtLevel(frame, p, n, fineLevel), radiance))
    {
        return true;
    }
    uint coarseLevel = min(fineLevel + 1u, kCacheMaxLevel);
    if (coarseLevel != fineLevel &&
        cacheLookupKey(frame, cacheKeyAtLevel(frame, p, n, coarseLevel), radiance))
    {
        return true;
    }
    radiance = float3(0.0);
    return false;
}

void cacheDepositAt(CacheStaging* staging, uint index, uint3 fixed)
{
    InterlockedAdd(staging[index].red, fixed.x);
    InterlockedAdd(staging[index].green, fixed.y);
    InterlockedAdd(staging[index].blue, fixed.z);
    InterlockedAdd(staging[index].count, 1u);
}

void cacheDepositKey(FrameConstants* frame, CacheStaging* staging, CacheKey k, uint3 fixed)
{
    uint oldest = 0;
    uint age = 0;
    for (uint i = 0; i < kCacheProbeWindow; ++i)
    {
        uint index = cacheIndex(k, i);
        uint previous;
        InterlockedCompareExchange(frame.radianceCache[index].fingerprint, 0u, k.fingerprint, previous);
        if (previous == 0u || previous == k.fingerprint)
        {
            // Not stolen before cache_resolve has folded in this deposit.
            if (frame.radianceCache[index].lastUsed != frame.frameIndex)
            {
                frame.radianceCache[index].lastUsed = frame.frameIndex;
            }
            cacheDepositAt(staging, index, fixed);
            return;
        }
        uint unused = frame.frameIndex - frame.radianceCache[index].lastUsed;
        if (unused > age)
        {
            oldest = index;
            age = unused;
        }
    }
    // A fast camera meets new cells faster than cache_resolve evicts old ones (Stress-7b): without
    // this the window stays full and every hit in the new cell continues its path.
    if (age < kCacheStealFrames)
    {
        return;
    }
    uint owner = frame.radianceCache[oldest].fingerprint;
    uint previous;
    // Emptied before it changes hands, so that no lookup of the new cell finds the old radiance.
    frame.radianceCache[oldest].radianceB = 0u;
    InterlockedCompareExchange(frame.radianceCache[oldest].fingerprint, owner, k.fingerprint, previous);
    if (previous == owner || previous == k.fingerprint)
    {
        frame.radianceCache[oldest].lastUsed = frame.frameIndex;
        cacheDepositAt(staging, oldest, fixed);
    }
}

// The exposure of the staging sums cache_resolve folds in: the previous frame's, whose gi_trace
// deposited after its cache_resolve.
float cacheStagingExposure(FrameConstants* frame)
{
    return frame.exposure / frame.exposureRatio;
}

// Adds one estimate of the indirect diffuse radiance at (p, n), exposed with `exposure`, to both fine
// LOD L and coarse fallback LOD min(L + 1, 7). Before cache_resolve in the frame, `exposure` is
// cacheStagingExposure(); after it, the frame's own.
void cacheDeposit(FrameConstants* frame, CacheStaging* staging, float exposure, float3 p, float3 n, float3 radiance)
{
    if (!all(isfinite(radiance)))
    {
        return;
    }
    uint3 fixed = uint3(clamp(radiance * exposure, 0.0, kCacheMaxExposed) * kCacheFixedScale + 0.5);
    uint fineLevel = cacheBaseLevel(p);
    cacheDepositKey(frame, staging, cacheKeyAtLevel(frame, p, n, fineLevel), fixed);
    uint coarseLevel = min(fineLevel + 1u, kCacheMaxLevel);
    if (coarseLevel != fineLevel)
    {
        cacheDepositKey(frame, staging, cacheKeyAtLevel(frame, p, n, coarseLevel), fixed);
    }
}
