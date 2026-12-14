// SPDX-License-Identifier: Apache-2.0
// Froxel volumetric fog (docs/rendering.md §4.5), Temporal and Mean frames with an active Fog:
// - fog_inject: per froxel, at a jittered point of its cell, the in-scattered radiance from two
//   NEE samples of the shared light selection (common/emitters.slang: directional lights and the
//   sky in atmosphere mode, then the finite emitters), each with its shadow ray, and one
//   phase-sampled indirect ray with free flight: the previous frame's source where it scatters
//   (multiple scattering, built up over frames), else the direct and radiance-cache light of the
//   surface it hits or the uniform environment. The source (albedo times that
//   radiance, exposed) blends into the reprojected history with weight kFogHistoryAlpha; points
//   outside the previous frustum or range restart. Froxels more than a slice behind the farthest
//   surface of their 3x3 column neighborhood (fog_tiles) are hidden from the camera but still
//   feed the GI, specular and multiple-scattering lookups, so instead of being skipped they
//   update on one frame in kFogHiddenPeriod, at kFogHiddenPeriod times the blend weight (the
//   same convergence time), and carry the reprojected history otherwise. The phase is per slice,
//   so whole waves skip.
// - fog_tiles: per froxel column, the farthest surface distance over its pixels, unprojected from
//   the depth buffer (a quarter of the G-buffer position's bandwidth; sky: kSkyDistance).
// - fog_integrate: front to back along each column, the closed-form transmittance of every
//   slice and the in-scattering sigma_s L (1 - T) / sigma_t = source (1 - T) it adds.
// Surfaces and the sky sample the result in remodulate (common/fog.slang applyFroxelFog).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/passes.slang";
import "kagami/shader_lib/scene.slang";
import "common/emitters.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/path.slang";
import "common/random.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<FogParams> gParams;

static const float kFogHistoryAlpha = 0.05;
static const uint kFogHiddenPeriod = 4;
// Texture mip level at indirect-ray hits: froxels are coarse.
static const float kFogTextureLod = 4.0;

// Where the camera-relative point q was in the previous frame's froxel volume, in texture
// coordinates; false when it lies outside that frustum or range.
bool previousFroxel(FrameConstants* frame, float3 q, out float3 uvw)
{
    float4 clip = mul(frame.prevViewProjection, float4(q, 1.0));
    uvw = float3(clip.xy / max(clip.w, 1e-6) * 0.5 + 0.5,
                 froxelSlice(length(q - frame.prevOriginDelta)) / float(kFroxelDepth));
    return clip.w > 0.0 && all(uvw >= 0.0) && all(uvw <= 1.0);
}

float3 previousSource(float3 uvw)
{
    SamplerState s = gSamplers[NonUniformResourceIndex(gParams.frame.fogSampler)];
    // Pre-exposed with the previous frame's exposure.
    return gSampledTextures3D[NonUniformResourceIndex(gParams.history)].SampleLevel(s, saturate(uvw), 0.0).rgb *
           gParams.frame.exposureRatio;
}

// The farthest surface over the 3x3 columns around `column`: surfaces sample the volume
// trilinearly, so a neighbor column's surface needs this column's slices up to it.
float farthestSurface(uint2 column, uint2 grid)
{
    float farthest = 0.0;
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            uint2 c = uint2(clamp(int2(column) + int2(x, y), int2(0), int2(grid) - 1));
            farthest = max(farthest, gStorageTextures[gParams.tiles][c].x);
        }
    }
    return farthest;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void fogInjectMain(uint3 id : SV_DispatchThreadID)
{
    uint3 grid;
    gStorageTextures3D[gParams.source].GetDimensions(grid.x, grid.y, grid.z);
    if (any(id >= grid))
    {
        return;
    }
    FrameConstants* frame = gParams.frame;
    Random random = Random(uint2(id.x, id.y + id.z * grid.y), frame.frameIndex, 11);
    float3 jitter = float3(random.next2(), random.next());
    float2 uv = (float2(id.xy) + jitter.xy) / float2(grid.xy);
    float3 direction = cameraRay(frame, uv * float2(frame.extent));
    float3 p = direction * froxelDistance(float(id.z) + jitter.z);

    float3 uvw = float3(0.0);
    bool reprojected = gParams.historyValid != 0 && previousFroxel(frame, p, uvw);
    float alpha = kFogHistoryAlpha;
    if (reprojected && id.z > 0 && froxelDistance(float(id.z) - 1.0) > farthestSurface(id.xy, grid.xy))
    {
        if ((id.z + frame.frameIndex) % kFogHiddenPeriod != 0)
        {
            gStorageTextures3D[gParams.source][id] = float4(previousSource(uvw), 1.0);
            return;
        }
        alpha *= float(kFogHiddenPeriod);
    }

    float3 incident = float3(0.0);
    if ((frame.flags & kFrameDirectLighting) != 0)
    {
        for (uint i = 0; i < 2; ++i)
        {
            uint kind;
            LightSample ls = sampleEmitters(frame, p, float3(random.next(), random.next2()), kind);
            if (ls.valid)
            {
                incident += 0.5 * hgPhase(frame.fogG, dot(direction, ls.direction)) * ls.value *
                            shadowTransmittance(frame, p, ls.direction, ls.distance);
            }
        }
    }
    if ((frame.flags & kFrameIndirectLighting) != 0)
    {
        // Indirect light: one phase-sampled ray (weight 1) with free flight through the fog. A
        // scattering event before the hit returns the previous frame's source there (outside the
        // volume, its nearest froxel), so multiple scattering builds up over frames; a surface
        // returns its NEE and cached indirect radiance, a miss the sky NEE left out.
        float3 l = sampleHg(frame.fogG, direction, random.next2());
        PathVertex x;
        bool found = traceVertex(frame, p, l, kFogTextureLod, kRayMaskAll, x);
        float scatter = fogFreeFlight(frame, p, l, random.next());
        if (scatter < (found ? x.distance : kSkyDistance))
        {
            if (gParams.historyValid != 0)
            {
                float3 uvw;
                previousFroxel(frame, p + l * scatter, uvw);
                incident += previousSource(uvw) / frame.exposure;
            }
        }
        else
        {
            incident += found ? vertexDirect(frame, x, random) + cachedIndirect(frame, x) : missRadiance(frame, l);
        }
    }
    float3 source = frame.fogAlbedo * incident * frame.exposure;

    if (reprojected)
    {
        source = lerp(previousSource(uvw), source, alpha);
    }
    if (!all(isfinite(source)))
    {
        source = float3(0.0);
    }
    gStorageTextures3D[gParams.source][id] = float4(source, 1.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void fogIntegrateMain(uint3 id : SV_DispatchThreadID)
{
    uint3 grid;
    gStorageTextures3D[gParams.scattering].GetDimensions(grid.x, grid.y, grid.z);
    if (any(id.xy >= grid.xy))
    {
        return;
    }
    FrameConstants* frame = gParams.frame;
    float2 uv = (float2(id.xy) + 0.5) / float2(grid.xy);
    float3 direction = cameraRay(frame, uv * float2(frame.extent));
    float3 inScattered = float3(0.0);
    float transmittance = 1.0;
    float start = 0.0;
    for (uint slice = 0; slice < grid.z; ++slice)
    {
        float end = froxelDistance(float(slice + 1));
        float segment = fogTransmittance(frame, direction * start, direction, end - start);
        float3 source = gStorageTextures3D[gParams.source][uint3(id.xy, slice)].rgb;
        inScattered += transmittance * source * (1.0 - segment);
        transmittance *= segment;
        gStorageTextures3D[gParams.scattering][uint3(id.xy, slice)] = float4(inScattered, transmittance);
        start = end;
    }
}

groupshared uint gTileFarthest;

// One group per froxel column: the farthest surface distance over the pixels whose centers
// fall in the column (rounded outwards). Distances are non-negative, so their bits order like
// the floats.
[shader("compute")]
[numthreads(8, 8, 1)]
void fogTilesMain(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID)
{
    FrameConstants* frame = gParams.frame;
    uint2 grid;
    gStorageTextures[gParams.tiles].GetDimensions(grid.x, grid.y);
    if (all(local.xy == 0))
    {
        gTileFarthest = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    uint2 begin = group.xy * frame.extent / grid;
    uint2 end = min(((group.xy + 1) * frame.extent + grid - 1) / grid, frame.extent);
    float farthest = 0.0;
    for (uint y = begin.y + local.y; y < end.y; y += 8)
    {
        for (uint x = begin.x + local.x; x < end.x; x += 8)
        {
            float depth = gSampledTextures[NonUniformResourceIndex(gParams.depth)].Load(int3(x, y, 0)).r;
            float distance = kSkyDistance;
            if (depth > 0.0)
            {
                float2 ndc = (float2(x, y) + 0.5) / float2(frame.extent) * 2.0 - 1.0;
                float4 q = mul(frame.inverseViewProjection, float4(ndc, depth, 1.0));
                distance = length(q.xyz / q.w);
            }
            farthest = max(farthest, distance);
        }
    }
    InterlockedMax(gTileFarthest, asuint(farthest));
    GroupMemoryBarrierWithGroupSync();
    if (all(local.xy == 0))
    {
        gStorageTextures[gParams.tiles][group.xy] = float4(asfloat(gTileFarthest), 0.0, 0.0, 0.0);
    }
}
