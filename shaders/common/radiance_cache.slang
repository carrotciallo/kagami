// SPDX-License-Identifier: Apache-2.0
// World-space radiance cache (docs/rendering.md §5.1, Charter §10.1(a)): the indirect diffuse
// reflected radiance of world-stable cells, keyed by level of detail and normal axis, in an
// open-addressed table of kCacheSlots slots, and in fog the light scattered by the air outside the
// froxel volume (cacheFogLookup). Training paths (shaders/cache.slang) and GI paths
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
static const uint kCacheLevels = 4; // A deposit reaches its cell and the three next coarser ones.
static const uint kCacheYoungSamples = 16;
// Fog cells (cacheFogLookup) have one level, this many above the surface cells': 0.2 m up to 8 m away.
static const uint kCacheFogLevel = 3;
static const uint kCacheFogAxis = 6; // In place of normalAxis; 7: the directions of the same cell.
static const uint kCacheDirectAxis = 8; // Added to normalAxis: what the lamps, the sun and the sky light directly.
static const uint kCacheEvictFrames = 64;
// A new cell whose probe window is full takes the window's slot unused for longest, if no frame
// used it for this long.
static const uint kCacheStealFrames = 2;
// Staging sums are exposed radiance (nits times exposure) in 19.13 fixed point. A cell takes
// kCacheMaxDeposits deposits of up to kCacheMaxExposed per channel a frame, so its sums stay below
// 2^32. The cap has to stay far above the display range: the sun patch of a narrow window is most of
// the light in its room, and a cap of 64 lost 10 % of it (docs/rendering.md §5.1).
static const float kCacheFixedScale = 8192.0;
static const float kCacheMaxExposed = 1023.0;
static const uint kCacheMaxDeposits = 512;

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

// An orthographic view sees everything in it as large as at orthographicDistance: levels follow the
// distance from its axis instead (docs/orthographic.md).
uint cacheBaseLevel(FrameConstants* frame, float3 p)
{
    float distance = max(length(p), 1e-6);
    if (frame.eye.w == 0.0)
    {
        distance = max(length(p - frame.eye.xyz * dot(p, frame.eye.xyz)), frame.orthographicDistance);
    }
    return uint(clamp(floor(log2(distance / kCacheLodDistance)), 0.0, float(kCacheMaxLevel)));
}

// The key of camera-relative point `p` with normal axis `axis` at explicit LOD `level`.
// Cells are addressed modulo 2^32 (docs/rendering.md §5.1): the CPU passes the camera's level-0
// cell reduced to 32 bits, and the wrapping add and logical shift give the level-L cell modulo
// 2^(32 - L) at any camera position, without a seam where the signed value would wrap.
CacheKey cacheKeyOnAxis(FrameConstants* frame, float3 p, uint axis, uint level)
{
    uint3 camera = uint3(int3(frame.cacheCellX, frame.cacheCellY, frame.cacheCellZ));
    uint3 cell = (camera + uint3(int3(floor((p + frame.cacheRemainder) / kCacheCellSize)))) >> level;
    uint tag = level | (axis << 4); // Levels reach kCacheMaxLevel + kCacheLevels - 1 < 16.
    CacheKey k;
    k.fingerprint = max(pcgHash(cell.x ^ pcgHash(cell.y ^ pcgHash(cell.z ^ pcgHash(tag)))), 1u);
    // An independent second hash places the probe window.
    k.slot = pcgHash(cell.z + pcgHash(cell.x + pcgHash(cell.y + pcgHash(tag ^ 0x68E31DA4u))));
    return k;
}

CacheKey cacheFogKey(FrameConstants* frame, float3 p, uint part)
{
    return cacheKeyOnAxis(frame, p, kCacheFogAxis + part, cacheBaseLevel(frame, p) + kCacheFogLevel);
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

// The samples behind the cell `k` (0: unknown) and its mean radiance.
uint cacheLookupKey(FrameConstants* frame, CacheKey k, out float3 radiance)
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
            return slotCount(s);
        }
    }
    radiance = float3(0.0);
    return 0;
}

// The cached indirect diffuse radiance at (p, n): the fine cell once it holds kCacheYoungSamples,
// as only fine cells keep thin-wall boundaries. A younger cell is mostly noise that every ray
// ending in it repeats, so the coarser cells around it make up for the missing samples.
bool cacheLookup(FrameConstants* frame, float3 p, float3 n, out float3 radiance)
{
    return cacheSamples(frame, p, normalAxis(n), radiance) > 0;
}

// The same on `axis`, and the samples behind it, up to kCacheYoungSamples.
uint cacheSamples(FrameConstants* frame, float3 p, uint axis, out float3 radiance)
{
    uint base = cacheBaseLevel(frame, p);
    float3 sum = float3(0.0);
    uint samples = 0;
    for (uint i = 0; i < kCacheLevels && samples < kCacheYoungSamples; ++i)
    {
        float3 mean;
        uint count = min(cacheLookupKey(frame, cacheKeyOnAxis(frame, p, axis, base + i), mean),
                         kCacheYoungSamples - samples);
        sum += mean * float(count);
        samples += count;
    }
    radiance = sum / float(max(samples, 1u));
    return samples;
}

// The light that the fog at `p` scatters into any one direction, averaged over directions
// (docs/rendering.md §4.5), and its luminance bands (xyz: band 1, w: band 0), as the froxel volumes
// hold them. fog_inject trains it at points outside those.
bool cacheFogLookup(FrameConstants* frame, float3 p, out float3 radiance, out float4 bands)
{
    float3 directions;
    uint samples = min(cacheLookupKey(frame, cacheFogKey(frame, p, 0), radiance),
                       cacheLookupKey(frame, cacheFogKey(frame, p, 1), directions));
    float l = luminance(radiance);
    bands = float4(3.0 * (directions - l), l);
    return samples > 0;
}

// The samples behind the fog cell at `p`.
uint cacheFogSamples(FrameConstants* frame, float3 p)
{
    float3 mean;
    return cacheLookupKey(frame, cacheFogKey(frame, p, 0), mean);
}

void cacheDepositAt(CacheStaging* staging, uint index, uint3 fixed)
{
    uint deposits;
    InterlockedAdd(staging[index].count, 1u, deposits);
    if (deposits < kCacheMaxDeposits)
    {
        InterlockedAdd(staging[index].red, fixed.x);
        InterlockedAdd(staging[index].green, fixed.y);
        InterlockedAdd(staging[index].blue, fixed.z);
    }
}

void cacheDepositKey(FrameConstants* frame, CacheStaging* staging, CacheKey k, uint3 fixed)
{
    uint oldest = 0;
    uint lastUsed = 0;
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
                uint prevUsed;
                InterlockedExchange(frame.radianceCache[index].lastUsed, frame.frameIndex, prevUsed);
                uint currentFp;
                InterlockedOr(frame.radianceCache[index].fingerprint, 0u, currentFp);
                if (currentFp != k.fingerprint)
                {
                    return;
                }
            }
            cacheDepositAt(staging, index, fixed);
            return;
        }
        uint used = frame.radianceCache[index].lastUsed;
        if (frame.frameIndex - used > age)
        {
            oldest = index;
            lastUsed = used;
            age = frame.frameIndex - used;
        }
    }
    // A fast camera meets new cells faster than cache_resolve evicts old ones (Stress-7b): without
    // this the window stays full and every hit in the new cell continues its path.
    if (age < kCacheStealFrames)
    {
        return;
    }
    // One thread takes the slot: the others, and one whose slot was used meanwhile, lose this deposit.
    uint claimed;
    InterlockedCompareExchange(frame.radianceCache[oldest].lastUsed, lastUsed, frame.frameIndex, claimed);
    if (claimed != lastUsed)
    {
        return;
    }
    // Emptied before it changes hands, so that no lookup of the new cell finds the old radiance.
    uint oldB;
    InterlockedExchange(frame.radianceCache[oldest].radianceB, 0u, oldB);
    DeviceMemoryBarrier();
    uint previous;
    InterlockedExchange(frame.radianceCache[oldest].fingerprint, k.fingerprint, previous);
    cacheDepositAt(staging, oldest, fixed);
}

uint3 cacheFixed(float3 exposed)
{
    return uint3(clamp(exposed, 0.0, kCacheMaxExposed) * kCacheFixedScale + 0.5);
}

// Adds one estimate of cacheFogLookup's radiance at `p`, exposed with `exposure`: `nee` arriving from
// direction `neeFrom` and `rest` from `restFrom`. The directions add up as luminance * (1 + w),
// which is never negative.
void cacheFogDeposit(FrameConstants* frame, CacheStaging* staging, float exposure, float3 p, float3 nee,
                     float3 neeFrom, float3 rest, float3 restFrom)
{
    float3 directions = luminance(nee) * (1.0 + neeFrom) + luminance(rest) * (1.0 + restFrom);
    if (all(isfinite(nee + rest)))
    {
        cacheDepositKey(frame, staging, cacheFogKey(frame, p, 0), cacheFixed((nee + rest) * exposure));
        cacheDepositKey(frame, staging, cacheFogKey(frame, p, 1), cacheFixed(directions * exposure));
    }
}

// Adds one estimate of the indirect diffuse radiance at (p, n), exposed with `exposure`, to its cell
// and the kCacheLevels - 1 next coarser ones. Before cache_resolve in the frame, `exposure` is
// CacheUpdateParams::stagingExposure; after it, the frame's own.
void cacheDeposit(FrameConstants* frame, CacheStaging* staging, float exposure, float3 p, float3 n, float3 radiance)
{
    cacheDepositOnAxis(frame, staging, exposure, p, normalAxis(n), radiance);
}

void cacheDepositOnAxis(FrameConstants* frame, CacheStaging* staging, float exposure, float3 p, uint axis,
                        float3 radiance)
{
    if (!all(isfinite(radiance)))
    {
        return;
    }
    uint3 fixed = cacheFixed(radiance * exposure);
    uint base = cacheBaseLevel(frame, p);
    for (uint i = 0; i < kCacheLevels; ++i)
    {
        cacheDepositKey(frame, staging, cacheKeyOnAxis(frame, p, axis, base + i), fixed);
    }
}
