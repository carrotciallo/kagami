// SPDX-License-Identifier: Apache-2.0
// The light of surfaces that the camera saw in the previous frame (docs/rendering.md §6.4): where a ray ends on one,
// beside a lighting grid, the histories of the denoiser know that light, averaged over many frames. A new sample of
// one lamp among hundreds is right only in the mean over thousands of rays, and the few that a glossy surface sends
// showed as blotches. The ray decides what is seen; nothing is looked for in the image.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/geometry.slang";
import "common/color.slang";
import "common/path.slang";
import "common/radiance_cache.slang";
import "common/random.slang";
import "common/restir_di.slang";
import "common/sampling.slang";

static const float kSeenRoughness = 0.35;   // Of the smoothest surface that looks about the same from everywhere.
static const float kSeenPlane = 0.01;       // Of the distance from the camera.
static const float kSeenCosine = 0.9;
static const float kSeenLength = 4.0;       // Frames from which on a history serves.
static const float kSeenCoverage = 0.25;    // Of the bilinear weight.

// One in so many rays that find the direct light in the cache samples it all the same, for the cache.
static const float kCacheDirectTraining = 0.125;

// Direct light that `x` sends back along the ray, as vertexDirect samples it. Beside a lighting grid the cache holds
// that of rough surfaces too, in cells of its own, which every ray that ends there trains: as with seenLight, but for
// what the camera did not see. `lookup`: whether the cells are small enough here.
float3 cachedDirect(FrameConstants* frame, CacheStaging* staging, inout PathVertex x, bool lookup, inout Random random,
                    float specularShare, float lightAlpha)
{
    float3 diffuse = layeredDiffuse(x.lobes) + layeredTransmission(x.lobes);
    bool cached = (frame.flags & kFrameLightingGrid) != 0 && directLightingOn(frame) && x.cacheable &&
                  cacheHoldsSpecular(x.lobes, diffuse);
    float3 known = float3(0.0);
    bool found = cached && lookup && cacheLookup(frame, x.position, x.geometric, known, kCacheDirect);
    if (found && random.next() >= kCacheDirectTraining)
    {
        return known;
    }
    float3 direct = vertexDirect(frame, x, random, specularShare, lightAlpha);
    if (cached)
    {
        cacheDeposit(frame, staging, frame.exposure, x.position, x.geometric, direct, kCacheDirect);
    }
    return found ? known : direct;
}

// The light, but for emission, that `y` sends back along the ray; false where the previous frame does not know it.
// Only of surfaces without smooth lobes: what those send back depends on where to. A rough metal looks different from
// there too, but by less than what the one ray that would go on from it in search of a lamp is off.
bool seenLight(FrameConstants* frame, SeenLight seen, PathVertex y, out float3 radiance)
{
    radiance = float3(0.0);
    float3 diffuse = layeredDiffuse(y.lobes) + layeredTransmission(y.lobes);
    bool smooth = baseRoughness(y.lobes) < kSeenRoughness ||
                  (y.lobes.coat > 0.0 && y.lobes.coatRoughness < kSeenRoughness);
    if (seen.surfaces == nullptr || !y.cacheable || smooth || y.lobes.dielectric > 0.0)
    {
        return false;
    }
    float4 clip = mul(frame.prevViewProjection, float4(y.position + y.displacement, 1.0));
    if (clip.w <= 0.0)
    {
        return false;
    }
    float2 p = (clip.xy / clip.w * 0.5 + 0.5) * float2(frame.prevInternalExtent) - 0.5;
    int2 base = int2(floor(p));
    float2 f = p - float2(base);
    float3 before = y.position + y.displacement - frame.prevOriginDelta;
    float tolerance = kSeenPlane * footprintDistance(frame, y.position);
    float3 diffuseSum = float3(0.0);
    float3 specularSum = float3(0.0);
    float weights = 0.0;
    for (uint i = 0; i < 4; ++i)
    {
        int2 q = base + int2(i & 1, i >> 1);
        if (any(q < 0) || any(q >= int2(frame.prevInternalExtent)))
        {
            continue;
        }
        DiSurface s = seen.surfaces[uint(q.y) * frame.prevInternalExtent.x + uint(q.x)].surface;
        float3 n = unpackOctahedral(s.normal);
        if ((s.material & (1u << 24)) == 0 || abs(dot(n, s.position - before)) > tolerance ||
            dot(n, y.geometric) < kSeenCosine)
        {
            continue;
        }
        float4 indirect = gStorageTextures[seen.diffuse][uint2(q)];
        float4 direct = gStorageTextures[seen.direct][uint2(q)];
        float w = ((i & 1) != 0 ? f.x : 1.0 - f.x) * ((i >> 1) != 0 ? f.y : 1.0 - f.y);
        if (indirect.a >= kSeenLength)
        {
            diffuseSum += (indirect.rgb + direct.rgb) * w;
            specularSum += (gStorageTextures[seen.specular][uint2(q)].rgb + direct.rgb) * w;
            weights += w;
        }
    }
    if (weights < kSeenCoverage)
    {
        return false;
    }
    float3 specular = specularAlbedo(y.lobes, dot(y.material.normal, y.v));
    radiance = (diffuseSum * diffuse + specularSum * specular) * (frame.exposureRatio / (frame.exposure * weights));
    return true;
}
