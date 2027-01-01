// SPDX-License-Identifier: Apache-2.0
// Froxel volumetric fog (docs/rendering.md §4.5), Temporal and Mean frames with an active Fog:
// - fog_inject: per froxel, at a jittered point of its cell, the in-scattered radiance from every directional
//   light and mirror image of one that reaches it and from an NEE sample of the other emitters
//   (common/emitters.slang; two without directional lights), each with its shadow ray, and one indirect ray
//   (half phase-sampled towards the camera, half uniform) with free flight: the previous frame's
//   source towards this froxel where it scatters (multiple scattering, built up over frames), else
//   the direct and radiance-cache light of the surface it hits or the uniform environment. Three
//   sources come out: towards the camera (albedo times the phase-weighted radiance, exposed),
//   which the camera column integrates, and the luminance bands 0 and 1 of albedo times the NEE
//   light and of albedo times the indirect light, which turn it towards other directions
//   (common/fog.slang fogSourceToward: GI, specular and multiple-scattering lookups). Outside the
//   volume those lookups read the radiance cache's fog cells, which the indirect rays that pass through young cells train too. Points
//   behind their pixel's surface in its slice, or inside solids, move in front of them. All
//   blend into the history reprojected from the cell center, with weight 4 / (n + 3)
//   over its first frames, then kFogHistoryAlpha; points outside the previous frustum or range
//   restart. Froxels more than a slice behind the farthest surface of their 3x3 column
//   neighborhood (fog_tiles) are hidden from the camera but still feed the GI, specular and
//   multiple-scattering lookups, so instead of being skipped they update on one frame in
//   kFogHiddenPeriod, at kFogHiddenPeriod times the blend weight (the same convergence time), and
//   carry the reprojected history otherwise. The phase is per slice, so whole waves skip.
//   Settled froxels trace their indirect ray only every kFogIndirectPeriod frames, by slice too.
//   A second dispatch (fogCellsMain) trains the fog cells that lookups requested.
//   Froxels without a medium, away from every local fog volume, hold zero.
// - fog_tiles: per froxel column, the farthest surface distance over its pixels, unprojected from
//   the depth buffer (a quarter of the G-buffer position's bandwidth; sky: kSkyDistance).
// - fog_integrate: front to back along each column, the closed-form transmittance of every
//   slice and the in-scattering sigma_s L (1 - T) / sigma_t = source (1 - T) it adds, with the
//   source filtered over the 5x5 columns around it within the slice (contrast-gated binomial weights): a
//   froxel's history still carries per-frame noise at its alpha, which surfaces showed as
//   froxel-sized blotches.
// Surfaces and the sky sample the result in remodulate (common/fog.slang applyFroxelFog).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/passes.slang";
import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/fog.slang";
import "common/fog_gather.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/mirror_lights.slang";
import "common/path.slang";
import "common/radiance_cache.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/signals.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<FogParams> gParams;

static const float kFogHistoryAlpha = 0.05;
static const float kFogHistoryFrames = 80.0; // Past the ramp to kFogHistoryAlpha at update 77.
// The same for the light without shafts while nothing in the scene moves: its noise is slow and wide.
static const float kFogStillAlpha = 0.02;
static const float kFogStillFrames = 200.0; // Past the ramp to kFogStillAlpha at update 197.
static const uint kFogHiddenPeriod = 4;
// Settled froxels trace their indirect ray every so many frames, alternating by slice: whole groups skip it
// together, as a few rays cost a group almost as much as all, and the sum along the view evens the steps out.
static const uint kFogIndirectPeriod = 2;
// How far one ray may raise the light of a froxel with kFogOutlierFrames updates, as a multiple of what it has: the
// indirect ray, and the one to a lamp. Rays that find a sunlit patch by chance left glowing dots, most of all behind
// surfaces, where mirrors show the air and every update weighs kFogHiddenPeriod times as much. A lamp that lights up
// still gains a factor per frame.
static const float kFogRayOutlier = 3.0;
static const float kFogRayFloor = 0.1; // Exposed: a black froxel lights up, too.
static const float kFogOutlierFrames = 12.0; // Below kFogMovedFrames.
// Up to this age a froxel follows its indirect ray through kFogColdEvents scattering events.
static const float kFogColdFrames = 16.0;
static const uint kFogColdEvents = 7;
// Extinction (1/m) above which bright fog keeps following some rays through more events.
static const float kFogDense = 0.1;
// History that a froxel keeps when light from a moving mirror reaches it or has just left it. More than
// kFogColdFrames, or each step of a light would bring back the first frames' wide filter.
static const float kFogMovedFrames = 17.0;
// Fog cells with fewer samples also take those of the rays that pass through them.
static const uint kFogCellYoungSamples = 32;
// Without a previous volume to end in, every ray takes up to this many.
static const uint kFogFirstEvents = 24;
// Contrast at which fog_integrate's filter rejects a tap, once a froxel has kFogGateFrames updates;
// double for every kFogGateHalving fewer.
static const float kFogGate = 5.0;
static const float kFogGateFrames = 64.0;
static const float kFogGateHalving = 8.0;
// How far a froxel may exceed the second brightest of 10 neighbors.
static const float kFogOutlier = 2.0;
// Binomial weights of fog_integrate's source filter.
static const float kSourceFilter[5] = { 1.0 / 16.0, 4.0 / 16.0, 6.0 / 16.0, 4.0 / 16.0, 1.0 / 16.0 };
// Texture mip level at indirect-ray hits: froxels are coarse.
static const float kFogTextureLod = 4.0;

// Where the camera-relative point q was in the previous frame's froxel volume, in texture
// coordinates; false when it lies outside that frustum or range.
bool previousFroxel(FrameConstants* frame, float3 q, out float3 uvw)
{
    float4 clip = mul(frame.prevViewProjection, float4(q, 1.0));
    uvw = float3(clip.xy / max(clip.w, 1e-6) * 0.5 + 0.5,
                 froxelSlice(frame.prevFogRange, max(viewDistance(frame, q - frame.prevOriginDelta), 0.0)) /
                     float(kFroxelDepth));
    return clip.w > 0.0 && all(uvw >= 0.0) && all(uvw <= 1.0);
}

// `bands` (luminance bands, signed band 1) scaled uniformly to fit the Rgba16Float volumes: a
// mis-exposed spike saturates with its direction kept instead of turning infinite.
float4 clampBands(float4 bands)
{
    float largest = max(max(abs(bands.x), abs(bands.y)), max(abs(bands.z), abs(bands.w)));
    return largest > kMaxSignal ? bands * (kMaxSignal / largest) : bands;
}

// The previous frame's camera source (w unused), NEE and indirect luminance bands at
// `uvw`, rescaled from that frame's exposure.
void previousSource(float3 uvw, out float4 camera, out float4 nee, out float4 indirect)
{
    SamplerState s = gSamplers[NonUniformResourceIndex(gParams.frame.clampSampler)];
    float ratio = gParams.frame.exposureRatio;
    camera = gSampledTextures3D[NonUniformResourceIndex(gParams.history)].SampleLevel(s, saturate(uvw), 0.0);
    camera.rgb *= ratio;
    nee = gSampledTextures3D[NonUniformResourceIndex(gParams.historyDirection)].SampleLevel(s, saturate(uvw), 0.0) *
          ratio;
    indirect =
        gSampledTextures3D[NonUniformResourceIndex(gParams.historyIndirect)].SampleLevel(s, saturate(uvw), 0.0) * ratio;
}

// The previous frame's volumes at `uvw` for a cell to carry on, from the taps on the requested
// side of the surfaces (`behind`, where `camera.w` is negative): between cell centers, plain
// filtering would mix the air behind a wall into the air in front of it again on every frame.
// Taps without a medium hold no light (`camera.w` is 0) and do not count either; when none is left,
// `camera.w` is 0 and the cell starts over.
void previousCell(float3 uvw, bool behind, out float4 camera, out float4 nee, out float4 indirect, out float4 soft)
{
    uint3 grid;
    gStorageTextures3D[gParams.source].GetDimensions(grid.x, grid.y, grid.z);
    Texture3D<float4> cameras = gSampledTextures3D[NonUniformResourceIndex(gParams.history)];
    Texture3D<float4> nees = gSampledTextures3D[NonUniformResourceIndex(gParams.historyDirection)];
    Texture3D<float4> softs = gSampledTextures3D[NonUniformResourceIndex(gParams.historySoft)];
    Texture3D<float4> indirects = gSampledTextures3D[NonUniformResourceIndex(gParams.historyIndirect)];
    float3 x = uvw * float3(grid) - 0.5;
    int3 base = int3(floor(x));
    float3 f = x - float3(base);
    int3 last = int3(grid) - 1;
    camera = float4(0.0);
    nee = float4(0.0);
    indirect = float4(0.0);
    soft = float4(0.0);
    float weight = 0.0;
    for (uint i = 0; i < 8; ++i)
    {
        int3 corner = int3(i & 1u, (i >> 1u) & 1u, i >> 2u);
        float3 w3 = lerp(1.0 - f, f, float3(corner));
        float w = w3.x * w3.y * w3.z;
        int4 c = int4(clamp(base + corner, int3(0), last), 0);
        float4 tap = cameras.Load(c);
        if (tap.w == 0.0 || (tap.w < 0.0) != behind)
        {
            continue;
        }
        camera += w * float4(tap.rgb, abs(tap.w));
        nee += w * nees.Load(c);
        indirect += w * indirects.Load(c);
        float4 light = softs.Load(c);
        soft += w * float4(light.rgb, abs(light.w));
        weight += w;
    }
    if (weight <= 0.0)
    {
        return;
    }
    float scale = gParams.frame.exposureRatio / weight;
    camera = float4(camera.rgb * scale, camera.w / weight);
    nee *= scale;
    indirect *= scale;
    soft = float4(soft.rgb * scale, soft.w / weight);
}

// Whether the segment from `p` to the camera, along `towards`, first meets the back face of a
// one-sided surface; `front` is then just outside that surface. Cut-out texels count as covered.
bool insideSolid(FrameConstants* frame, float3 p, float3 towards, out float3 front)
{
    front = p;
    RayDesc ray;
    ray.Origin = p;
    ray.TMin = 0.0;
    ray.Direction = towards;
    ray.TMax = max(viewDistance(frame, p), 0.0);
    TraceHit hit;
    if (!traceClosest(frame, ray, kRayMaskAll, kFogTextureLod, hit))
    {
        return false;
    }
    InstanceRecord instance = frame.instances[hit.instance];
    if ((frame.materials[instance.material].flags & kMaterialDoubleSided) != 0)
    {
        return false;
    }
    MeshRecord mesh = frame.meshes[instance.mesh];
    uint3 i = primitiveIndices(mesh, instance.blasLod, hit.primitive);
    float3 p0 = transformPoint(instance.objectToWorld, mesh.vertices[i.x].position);
    float3 outward = cross(transformPoint(instance.objectToWorld, mesh.vertices[i.y].position) - p0,
                           transformPoint(instance.objectToWorld, mesh.vertices[i.z].position) - p0);
    if (dot(outward, towards) <= 0.0)
    {
        return false;
    }
    front = offsetRayOrigin(p + towards * hit.distance, normalize(outward));
    return true;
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

// A direction out of a scattering event on a ray along `direction`: half the samples follow the
// phase function, half are uniform, which keeps the weights of both the light scattered on along
// the ray and its average over directions within 2 (one-sample MIS).
float3 sampleScatter(float g, float3 direction, inout Random random, out float phase, out float pdf)
{
    float2 u = random.next2();
    float3 l = random.next() < 0.5 ? sampleHg(g, direction, u) : sampleHg(0.0, direction, u);
    phase = hgPhase(g, dot(direction, l));
    pdf = 0.5 * phase + 0.5 / (4.0 * kPi);
    return l;
}

// The first scattering event of a fog ray outside the froxel volume: what the radiance cache's fog
// cell there takes from the path.
struct FogCellSample
{
    bool valid;
    float3 position;
    float3 nee; // The NEE light, scattered evenly, and the direction it came from.
    float3 neeFrom;
    float3 restWeight; // Of the light that arrives along `restFrom`, scattered evenly.
    float3 restFrom;
    float3 radiance;   // The path's radiance and throughput right after the event.
    float3 throughput;
};

// The light that reaches `p` along the ray `direction`, by free flight through the fog. A surface
// returns its NEE and indirect radiance, a miss the sky NEE left out. A scattering event past the
// first `events` ends in the previous frame's source there, so multiple scattering builds up over
// frames. Earlier ones take an NEE sample and scatter on, as a volume with little history does not
// hold that light yet. So does the first one outside the volume, which trains the radiance cache's
// fog cell there; later ones end in their cell, or without one in the volume's nearest froxel.
float3 indirectLight(FrameConstants* frame, float3 p, float3 direction, uint events, inout Random random)
{
    float3 radiance = float3(0.0);
    float3 throughput = float3(1.0);
    FogCellSample cell = {};
    [loop]
    for (uint i = 0; i <= events + 1; ++i)
    {
        PathVertex x;
        bool found = traceVertex(frame, p, direction, kFogTextureLod, kRayMaskAll, x);
        FogEvent event = sampleFogEvent(frame, p, direction, random);
        if (event.distance >= (found ? x.distance : kSkyDistance))
        {
            float3 light = found ? vertexDirect(frame, x, random, continuationSpecularShare(x), kIndirectLightAlpha) +
                                       vertexIndirect(frame, x, kFogTextureLod, 0.0, random, true)
                                 : missRadiance(frame, direction);
            radiance += throughput * light;
            break;
        }
        p += direction * event.distance;
        float3 uvw;
        bool inside = previousFroxel(frame, p, uvw);
        bool trains = !inside && !cell.valid;
        if (i >= events && !trains)
        {
            float3 source = float3(0.0);
            if ((inside || !fogCellToward(frame, p, direction, true, source)) && gParams.historyValid != 0)
            {
                float4 camera;
                float4 nee;
                float4 indirect;
                previousSource(uvw, camera, nee, indirect);
                source = fogSourceToward(event.g, camera.rgb, nee, indirect, direction) / frame.exposure;
            }
            radiance += throughput * source;
            break;
        }
        float3 light = float3(0.0); // NEE, times the albedo.
        float3 lightFrom = float3(0.0);
        if (directLightingOn(frame))
        {
            uint kind;
            LightSample ls = sampleEmitters(frame, p, float3(random.next(), random.next2()), kind);
            if (ls.valid)
            {
                light = event.albedo * ls.value *
                        shadowTransmittance(frame, p, ls.direction, ls.distance, ls.mirrorLight);
                lightFrom = ls.direction;
            }
        }
        radiance += throughput * hgPhase(event.g, dot(direction, lightFrom)) * light;
        float phase;
        float pdf;
        direction = sampleScatter(event.g, direction, random, phase, pdf);
        throughput *= event.albedo * (phase / pdf);
        if (trains)
        {
            cell.valid = true;
            cell.position = p;
            cell.nee = light / (4.0 * kPi);
            cell.neeFrom = lightFrom;
            cell.restWeight = event.albedo / (4.0 * kPi * pdf);
            cell.restFrom = direction;
            cell.radiance = radiance;
            cell.throughput = throughput;
        }
    }
    if (cell.valid && cacheFogSamples(frame, cell.position) < kFogCellYoungSamples)
    {
        // A channel without throughput gathered nothing either.
        float3 rest = cell.restWeight * (radiance - cell.radiance) / max(cell.throughput, 1e-20);
        cacheFogDeposit(frame, gParams.cacheStaging, frame.exposure, cell.position, cell.nee, cell.neeFrom, rest,
                        cell.restFrom);
    }
    return radiance;
}

// The corner of a froxel nearest to the camera and the screen's origin.
float3 froxelCorner(FrameConstants* frame, uint3 id, uint3 grid)
{
    float2 pixel = float2(id.xy) / float2(grid.xy) * float2(frame.extent) - frame.jitter;
    return cameraRayOrigin(frame, pixel) + cameraRay(frame, pixel) * froxelDistance(frame.fogRange, float(id.z));
}

// The medium whose light froxel `id` holds, sampled at its point `p` on the camera ray. Local
// volumes cut through cells, and trilinear lookups reach the next one, so a volume within two cells
// of p counts. The last slice also lights the fog beyond the range (applyFroxelFog): without a
// medium of its own it moves `p` to the middle of the scattering there.
FogMedium cellMedium(FrameConstants* frame, uint3 id, uint3 grid, float3 origin, float3 direction, inout float3 p,
                     out float margin)
{
    margin = frame.fogVolumeCount > 0
                 ? 2.0 * distance(froxelCorner(frame, id, grid), froxelCorner(frame, id + 1, grid))
                 : 0.0;
    FogMedium medium = fogMediumAt(frame, p, margin);
    if (medium.extinction > 0.0 || id.z + 1 < grid.z)
    {
        return medium;
    }
    float3 end = origin + direction * frame.fogRange.y;
    float beyond = fogTransmittance(frame, end, direction, kSkyDistance);
    if (beyond < 1.0)
    {
        p = end + direction * fogFlightQuantile(frame, end, direction, kSkyDistance, beyond, 0.5);
        margin = kFogSurfaceMargin;
        medium = fogMediumAt(frame, p, margin);
    }
    return medium;
}

// Whether light that a mirror throws changes at `p`: it shines there or did in the previous frame, not
// counting shadows. The lights themselves do not count, or a sun that crosses the sky would keep all fog young.
bool mirrorLightMoved(FrameConstants* frame, float3 p)
{
    for (uint i = 0; i < frame.mirrorLightCount + frame.formerMirrorLightCount; ++i)
    {
        MirrorLight m = frame.mirrorLights[i];
        const float kSpread = 0.01; // Radians; twice the radius of the sun.
        float distance;
        float total;
        if ((i >= frame.mirrorLightCount || m.changed != 0) &&
            reachesMirrorLight(frame, m, p, -m.direction, kSpread, distance, total))
        {
            return true;
        }
    }
    return false;
}

// The share of a ray's `light` that a froxel takes which holds `held` after `frames` updates and blends at `step`.
float rayShare(float frames, float step, float held, float light)
{
    float limit = (kFogRayOutlier * held + kFogRayFloor) / step;
    return frames >= kFogOutlierFrames && light > limit ? limit / light : 1.0;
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
    Random random = Random(uint2(id.x, id.y + id.z * grid.y), frame.frameIndex, kRandomFroxelFog);
    float3 jitter = float3(random.next2(), random.next());
    // Unjittered screen position (froxelScreenUv): the TAA jitter must not move the cells.
    float2 screen = (float2(id.xy) + jitter.xy) / float2(grid.xy) * float2(frame.extent);
    float3 direction = cameraRay(frame, screen - frame.jitter);
    float3 origin = cameraRayOrigin(frame, screen - frame.jitter);
    float3 p = origin + direction * froxelDistance(frame.fogRange, float(id.z) + jitter.z);
    float margin;
    FogMedium medium = cellMedium(frame, id, grid, origin, direction, p, margin);
    float3 mediumPoint = p; // `p` may move in front of a surface below.
    if (medium.extinction <= 0.0)
    {
        gStorageTextures3D[gParams.source][id] = float4(0.0);
        gStorageTextures3D[gParams.sourceSoft][id] = float4(0.0);
        gStorageTextures3D[gParams.sourceDirection][id] = float4(0.0);
        gStorageTextures3D[gParams.sourceIndirect][id] = float4(0.0);
        return;
    }
    float3 uvw = float3(0.0);
    // Jitter the lighting sample, not the history lookup. Even a still camera would otherwise
    // mix neighboring columns at each blend and spread sunlight into shadow. Centering the
    // depth also keeps the next slice (potentially behind a wall) out of the history.
    float2 centerUv = (float2(id.xy) + 0.5) / float2(grid.xy);
    float2 center = centerUv * float2(frame.extent) - frame.jitter;
    // Behind every surface of its own column: the air there may be lit very differently.
    float tileFar = gStorageTextures[gParams.tiles][id.xy].x;
    float side = froxelDistance(frame.fogRange, float(id.z)) > tileFar ? -1.0 : 1.0;
    // Keep the reprojection point in front of a surface that intersects this slice, so moving
    // cameras do not reproject a front slice behind a wall.
    float centerDist = froxelDistance(frame.fogRange, float(id.z) + 0.5);
    centerDist = side > 0.0 ? min(centerDist, tileFar) : centerDist;
    float3 centerPoint = cameraRayOrigin(frame, center) + cameraRay(frame, center) * centerDist;
    bool reprojected = gParams.historyValid != 0 &&
                       previousFroxel(frame, centerPoint, uvw);
    // In cells of the previous volume, so that neither a surface in the slice nor a new range counts as motion.
    float3 stillUvw = float3(centerUv, froxelSlice(frame.prevFogRange, centerDist) / float(kFroxelDepth));
    float moveCells = reprojected ? length((uvw - stillUvw) * float3(grid)) : 0.0;
    float alpha = clamp(kFogHistoryAlpha + 0.15 * moveCells, kFogHistoryAlpha, 0.35);
    bool hidden = reprojected && id.z > 0 &&
                  froxelDistance(frame.fogRange, float(id.z) - 1.0) > farthestSurface(id.xy, grid.xy);
    if (hidden)
    {
        if ((id.z + frame.frameIndex) % kFogHiddenPeriod != 0)
        {
            float4 camera;
            float4 nee;
            float4 indirect;
            float4 soft;
            previousCell(uvw, side < 0.0, camera, nee, indirect, soft);
            if (camera.w > 0.0)
            {
                gStorageTextures3D[gParams.source][id] = float4(min(camera.rgb, float3(kMaxSignal)), side * camera.w);
                gStorageTextures3D[gParams.sourceSoft][id] = float4(min(soft.rgb, float3(kMaxSignal)), side * soft.w);
                gStorageTextures3D[gParams.sourceDirection][id] = clampBands(nee);
                gStorageTextures3D[gParams.sourceIndirect][id] = clampBands(indirect);
                return;
            }
        }
        alpha *= float(kFogHiddenPeriod);
    }

    // A point behind this pixel's surface that meets the back face of a one-sided surface on its
    // way to the camera lies inside a solid or under the ground, in its shadow: it moves in front
    // of that surface, the air whose light the GI, specular and trilinear lookups next to it
    // expect. The history stays the cell's own.
    // The pixel whose (jittered) sample is nearest: pixel p samples p + 0.5 + jitter.
    uint2 pixel = min(uint2(max(screen - frame.jitter, 0.0)), frame.extent - 1);
    float depth = gSampledTextures[NonUniformResourceIndex(gParams.depth)].Load(int3(pixel, 0)).r;
    if (depth > 0.0)
    {
        float2 ndc = (float2(pixel) + 0.5) / float2(frame.extent) * 2.0 - 1.0;
        float4 q = mul(frame.inverseViewProjection, float4(ndc, depth, 1.0));
        float surface = viewDistance(frame, q.xyz / q.w);
        float surfaceSlice = froxelSlice(frame.fogRange, surface);
        float3 front;
        if (viewDistance(frame, p) > surface && surfaceSlice > float(id.z))
        {
            // Here jitter.z lies in (f, 1) for the surface's fraction f of the slice: renormalized,
            // it spreads the point uniformly over (0, f), in front of the surface.
            float f = surfaceSlice - float(id.z);
            float u = (jitter.z - f) / max(1.0 - f, 1e-6);
            p = origin + direction * froxelDistance(frame.fogRange, float(id.z) + u * f);
        }
        else if (viewDistance(frame, p) > surface && insideSolid(frame, p, -direction, front))
        {
            p = front;
        }
    }

    float4 previousCamera = float4(0.0);
    float4 previousNee = float4(0.0);
    float4 previousSoft = float4(0.0);
    float4 previousIndirect = float4(0.0);
    if (reprojected)
    {
        previousCell(uvw, side < 0.0, previousCamera, previousNee, previousIndirect, previousSoft);
    }
    bool still = (frame.flags & kFrameDynamicLighting) == 0;
    float longest = still ? kFogStillFrames : kFogHistoryFrames;
    float frames = min(previousCamera.w + 1.0, longest);
    // The indirect light, and the light without shafts, follow a beam that moves only slowly: with the short history
    // as well, each ray that found the sunlit patch by chance left a glowing ball in the air behind the beam.
    float softFrames = min(previousSoft.w + 1.0, (frame.flags & kFrameLampsChanged) != 0 ? kFogMovedFrames : longest);
    if (frames > kFogMovedFrames && mirrorLightMoved(frame, p))
    {
        frames = kFogMovedFrames;
    }
    softFrames = (frame.flags & kFrameLightShafts) != 0 ? softFrames : frames;
    // Early samples lack the bounces that feed back through the fog and the cache. Give the accumulated history a
    // quarter of its usual weight until the steady blend takes over.
    float softRamp = 4.0 / (softFrames + 3.0);
    float softStep = max(alpha, softRamp);

    // The bands of FogGather::nee and `indirect`, l0 = E[lum / (4 pi q)] and b = E[3 lum w / (4 pi q)], turn
    // the source towards other directions (common/fog.slang fogSourceToward).
    FogGather gather = {};
    float4 indirect = float4(0.0);
    if ((frame.flags & kFrameDirectLighting) != 0)
    {
        // The directional lights are few, and a froxel is either in the light of each or not: drawing one of
        // them per frame made the shafts shimmer slowly, as the history smooths the noise over time.
        EmitterMix mix = frameMix(frame);
        uint samples = 2;
        if (mix.directional > 0.0)
        {
            uint images = mirrorLightsAt(frame, p);
            uint count = frame.directionalCount + countbits(images);
            [loop]
            for (uint i = 0; i < count; ++i)
            {
                LightSample ls;
                if (i < frame.directionalCount)
                {
                    ls = sampleLight(frame.lights[i], p, random.next2());
                }
                else
                {
                    ls = sampleMirrorLight(frame, firstbitlow(images), p, random.next2());
                    images &= images - 1;
                }
                bool shaft = (frame.flags & kFrameLightShafts) != 0 &&
                             (i < kMaxShaftSuns || i >= frame.directionalCount);
                gather.add(frame, ls, p, medium, mediumPoint, margin, direction, shaft);
            }
            float rest = mix.sky + mix.finite;
            samples = rest > 0.0 ? 1 : 0;
            mix = { 0.0, mix.sky / max(rest, 1e-6), mix.finite / max(rest, 1e-6) };
        }
        [loop]
        for (uint i = 0; i < samples; ++i)
        {
            uint draws = softFrames <= 2.0 * kFogMovedFrames ? kFogYoungLampDraws : kFogLampDraws;
            LightSample ls = sampleLamps(frame, mix, p, draws, random);
            float light = luminance(medium.albedo * ls.value) / (4.0 * kPi) * frame.exposure;
            ls.value *= rayShare(softFrames, softStep, luminance(previousSoft.rgb), light) / float(samples);
            gather.add(frame, ls, p, medium, mediumPoint, margin, direction, false);
        }
    }
    uint period = !hidden && softFrames >= kFogGateFrames ? kFogIndirectPeriod : 1;
    if ((frame.flags & kFrameIndirectLighting) != 0 && (id.z + frame.frameIndex) % period == 0)
    {
        float phase;
        float pdf;
        float3 l = sampleScatter(medium.g, direction, random, phase, pdf);
        pdf /= float(period);
        float maxAlbedo = max(medium.albedo.r, max(medium.albedo.g, medium.albedo.b));
        // In thin fog hardly a ray scatters twice.
        bool dense = maxAlbedo > 0.7 && medium.extinction > kFogDense;
        uint events = softFrames <= kFogColdFrames ? kFogColdEvents : (dense && random.next() < 0.5 ? 2 : 0);
        events = gParams.historyValid != 0 ? events : kFogFirstEvents;
        float3 incident = indirectLight(frame, p, l, events, random);
        float band0 = luminance(medium.albedo * incident) / (4.0 * kPi * pdf);
        float kept = rayShare(softFrames, softStep, previousIndirect.w, band0 * frame.exposure);
        float3 towards =
            fogScattering(frame, medium, mediumPoint, margin, dot(direction, l)) * incident * (kept / pdf);
        gather.camera += towards;
        gather.soft += towards;
        indirect = band0 * kept * float4(3.0 * l, 1.0);
    }
    float3 source = gather.camera * frame.exposure;
    float3 soft = gather.soft * frame.exposure;
    float4 nee = gather.nee * frame.exposure;
    indirect *= frame.exposure;

    if (reprojected)
    {
        float ramp = 4.0 / (frames + 3.0);
        float softAlpha = max(still ? alpha * (kFogStillAlpha / kFogHistoryAlpha) : alpha, softRamp);
        alpha = max(alpha, ramp);
        source = lerp(previousCamera.rgb, source, alpha);
        soft = lerp(previousSoft.rgb, soft, softAlpha);
        nee = lerp(previousNee, nee, alpha);
        indirect = lerp(previousIndirect, indirect, softStep);
    }
    if (!all(isfinite(source)) || !all(isfinite(nee)) || !all(isfinite(indirect)))
    {
        source = float3(0.0);
        soft = float3(0.0);
        nee = float4(0.0);
        indirect = float4(0.0);
    }
    // Stochastic f16 rounding keeps small EMA steps from stalling in high-albedo fog (#308).
    source = float3(stochasticHalf(source.r, random.next()), stochasticHalf(source.g, random.next()),
                    stochasticHalf(source.b, random.next()));
    soft = float3(stochasticHalf(soft.r, random.next()), stochasticHalf(soft.g, random.next()),
                  stochasticHalf(soft.b, random.next()));
    gStorageTextures3D[gParams.source][id] = float4(min(source, float3(kMaxSignal)), side * frames);
    gStorageTextures3D[gParams.sourceSoft][id] = float4(min(soft, float3(kMaxSignal)), side * softFrames);
    gStorageTextures3D[gParams.sourceDirection][id] = clampBands(nee);
    gStorageTextures3D[gParams.sourceIndirect][id] = clampBands(indirect);
}

// Trains the fog cells where lookups since the last frame's run read them: one NEE sample and one
// uniform indirect ray each. A cell holds the mean over its volume, and the air that the lookups of
// a room read is not spread over it like the rays of fog_inject.
[shader("compute")]
[numthreads(64, 1, 1)]
void fogCellsMain(uint id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    FogRequest request = frame.fogRequests[id];
    if (request.stamp == 0 || request.stamp == kFogRequestBusy)
    {
        return;
    }
    frame.fogRequests[id].stamp = 0;
    uint age = frame.frameIndex + 1 - request.stamp;
    if (age > 1 || (frame.flags & kFrameIndirectLighting) == 0)
    {
        return;
    }
    float3 p = request.position + (age == 1 ? frame.prevOriginDelta : float3(0.0));
    FogMedium medium = fogMediumAt(frame, p, kFogSurfaceMargin);
    if (medium.extinction <= 0.0) // The local volume there is gone.
    {
        return;
    }
    Random random = Random(uint2(id, 0), frame.frameIndex, kRandomFogCells);
    float3 light = float3(0.0);
    float3 lightFrom = float3(0.0);
    if (directLightingOn(frame))
    {
        uint kind;
        LightSample ls = sampleEmitters(frame, p, float3(random.next(), random.next2()), kind);
        if (ls.valid)
        {
            light = medium.albedo * ls.value * shadowTransmittance(frame, p, ls.direction, ls.distance, ls.mirrorLight);
            lightFrom = ls.direction;
        }
    }
    float3 l = sampleHg(0.0, float3(0.0, 1.0, 0.0), random.next2());
    float maxAlbedo = max(medium.albedo.r, max(medium.albedo.g, medium.albedo.b));
    uint cellEvents = cacheFogSamples(frame, p) < kFogCellYoungSamples ? kFogColdEvents : (maxAlbedo > 0.7 ? 4 : 0);
    float3 rest = medium.albedo * indirectLight(frame, p, l, cellEvents, random);
    cacheFogDeposit(frame, gParams.cacheStaging, frame.exposure, p, light / (4.0 * kPi), lightFrom, rest, l);
}

// Luminance of the source at `froxel`, 0 outside the volume.
float sourceLuminance(int3 froxel, uint3 grid)
{
    return all(froxel >= 0) && all(froxel < int3(grid))
               ? max(luminance(gStorageTextures3D[gParams.source][uint3(froxel)].rgb), 0.0)
               : 0.0;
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
    float2 screen = uv * float2(frame.extent) - frame.jitter;
    float3 origin = cameraRayOrigin(frame, screen);
    float3 direction = cameraRay(frame, screen);
    float3 inScattered = float3(0.0);
    float transmittance = 1.0;
    float start = 0.0;
    for (uint slice = 0; slice < grid.z; ++slice)
    {
        float end = froxelDistance(frame.fogRange, float(slice + 1));
        float segment = fogTransmittance(frame, origin + direction * start, direction, end - start);
        // Non-negative, so the center tap always keeps its weight and `weight` stays above zero.
        float4 own = gStorageTextures3D[gParams.source][uint3(id.xy, slice)];
        own.w = abs(own.w);
        // An indirect ray that finds a sunlit patch by chance leaves a froxel far above all others for
        // dozens of frames, and the gate below would keep it as a dot. The froxels of a light shaft have
        // neighbors on two sides, across the slice or, where it runs along the view, before and behind it.
        float center = max(luminance(own.rgb), 0.0);
        float2 brightest = float2(0.0);
        for (int i = 0; i < 10; ++i)
        {
            int3 o = i == 4 ? int3(0, 0, -1) : i == 9 ? int3(0, 0, 1) : int3(i % 3 - 1, i / 3 - 1, 0);
            float value = sourceLuminance(int3(id.xy, slice) + o, grid);
            brightest = value > brightest.x ? float2(value, brightest.x) : float2(brightest.x, max(brightest.y, value));
        }
        float limit = kFogOutlier * brightest.y;
        if (center > limit)
        {
            own.rgb *= limit / center;
            center = limit;
        }
        // A young froxel holds a few heavy-tailed samples: hardly a gate, or each outlier would stay a
        // dot. It closes as the history grows. Until kFogColdFrames the taps also lie twice as far
        // apart, and the odd slices fill the even ones' gaps.
        // So do those of the soft light, all that is left with the shafts in their maps.
        bool shafts = (frame.flags & kFrameLightShafts) != 0;
        bool young = shafts || own.w < kFogColdFrames;
        float gate = kFogGate * exp2(max(kFogGateFrames - own.w, 0.0) / kFogGateHalving);
        float weight = 0.0;
        float3 source = float3(0.0);
        for (int y = -2; y <= 2; ++y)
        {
            for (int x = -2; x <= 2; ++x)
            {
                int2 offset = int2(x, y);
                offset = young ? 2 * offset - sign(offset) * int(slice & 1u) : offset;
                uint2 c = uint2(clamp(int2(id.xy) + offset, int2(0), int2(grid.xy) - 1));
                // Reject taps across shaft edges. The center always survives, even at zero.
                float3 tap = x == 0 && y == 0 ? own.rgb : gStorageTextures3D[gParams.source][uint3(c, slice)].rgb;
                float value = max(luminance(tap), 0.0);
                float w = kSourceFilter[x + 2] * kSourceFilter[y + 2];
                w = max(center, value) > gate * min(center, value) ? 0.0 : w;
                source += w * tap;
                weight += w;
            }
        }
        source /= weight;
        inScattered += transmittance * source * (1.0 - segment);
        transmittance *= segment;
        gStorageTextures3D[gParams.scattering][uint3(id.xy, slice)] =
            float4(min(inScattered, float3(kMaxSignal)), transmittance);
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
                distance = viewDistance(frame, q.xyz / q.w);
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
