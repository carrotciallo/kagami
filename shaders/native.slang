// SPDX-License-Identifier: Apache-2.0
// The surfaces of a frame at the native extent under light of fewer pixels (docs/rendering.md §7.8):
//   surface   what the material of each native pixel makes of the light: its tint, motion and plane
//   mirrors   the same of what a flat mirror shows, in place of the mirror
//   edges     which native pixels lie apart from others, with light that no other surface touches
//   compose   the light of the network, spread within the surfaces, times that
// Both work on frame constants of the native extent, which have a jitter of their own. Glass, mirrors, toon surfaces and
// what blends over others have no tint here: they take that of the internal pixels (tint_upscale).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/atmosphere.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/environment.slang";
import "common/flat_mirror.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/material.slang";
import "common/opaque_surface.slang";
import "common/signals.slang";
import "common/tint.slang";
import "common/toon.slang";

[[vk::push_constant]] ConstantBuffer<NativeParams> gParams;

struct NativeSurface
{
    float3 normal; // Of the vertices; 0 for the sky.
    float3 tint;
    float3 motion; // reprojectedMotion().
    float depth;   // NativeParams::depth.
    float reactive;
};

// Distance along the view of depth-buffer value `d`.
float linearFromDepth(FrameConstants* frame, float d)
{
    return orthographic(frame) ? (1.0 - d) / length(frame.viewProjection[2].xyz) : -frame.frustumPlanes[4].w / max(d, 1e-9);
}

// The share of the light of a surface `distance` metres away that fog lets through.
float keptByFog(FrameConstants* frame, float2 uv, float3 direction, float distance)
{
    float kept = 1.0;
    if ((frame.flags & kFrameAtmosphere) != 0)
    {
        kept = applyAerialPerspective(frame.sky, uv, distance, float3(0.0)).a;
    }
    return kept * applyFroxelFog(frame, uv, direction, distance, float3(0.0)).a;
}

NativeSurface skySurface(FrameConstants* frame, uint2 pixel)
{
    float2 uv = (float2(pixel) + 0.5) / float2(frame.extent);
    float3 d = cameraRay(frame, float2(pixel) + 0.5);
    float3 background = environmentRadiance(frame, d) + directionalDisks(frame, d);
    NativeSurface n = {};
    if ((frame.flags & kFrameLightShafts) == 0)
    {
        // Sky has no MC noise: keep its exact exposed radiance so OIDN cannot bleed antenna/roof halos onto it.
        background = applyFroxelFog(frame, uv, d, kSkyDistance, background).rgb;
        n.tint = max(background, float3(0.0)) * gParams.exposure;
    }
    else
    {
        float kept = keptByFog(frame, uv, d, kSkyDistance);
        n.tint = shineTint(float4(background * gParams.exposure, 0.0)) * kept + kBlendedTint * (1.0 - kept);
    }
    n.motion = skyMotion(frame, pixel);
    return n;
}

float depthOf(FrameConstants* frame, float3 position)
{
    return linearDepth(frame, frame.viewProjection, mul(frame.viewProjection, float4(position, 1.0)));
}

// As networkGuidesMain. `share`: of the light that reaches the camera.
float3 tintOf(FrameConstants* frame, uint2 pixel, float3 position, MaterialSample m, float3 share)
{
    float3 v = directionToViewer(frame, position);
    BsdfLobes lobes = decompose(frame.bsdfLuts, m, v, false);
    float nv = dot(m.normal, v);
    float3 specular = max(specularAlbedo(lobes, nv), float3(1e-3));
    float distance = viewDistance(frame, position);
    float2 uv = (float2(pixel) + 0.5) / float2(frame.extent);
    float2 facingLight = relief(frame, gParams.way, gParams.lightExtent, uv, float4(position, distance), m.normal);
    float kept = keptByFog(frame, uv, -v, distance);
    float3 diffuse = max(diffuseAlbedo(lobes), float3(1e-3));
    float dielectric = smoothstep(0.005, 0.03, luminance(diffuse));
    return (diffuse * facingLight.x +
            specular * lerp(1.0, facingLight.y, indirectShare(lobes, nv, specular) * dielectric) +
            shineTint(float4(m.emission * gParams.exposure, 0.0))) * share * kept + kBlendedTint * (1.0 - kept);
}

NativeSurface opaqueSurface(FrameConstants* frame, uint2 vis, uint2 pixel)
{
    Surface s = visBufferSurface(frame, vis, pixel);
    MaterialSample m = evaluateMaterial(frame, s, 0.0);
    if (dot(m.normal, directionToViewer(frame, s.position)) <= kBsdfMinCos)
    {
        m.normal = s.geometricNormal;
    }
    NativeSurface n;
    n.normal = s.normal;
    n.tint = tintOf(frame, pixel, s.position, m, float3(1.0));
    n.motion = analyticMotion(frame, vis, pixel, s);
    bool mirror = flatMirror(s, m);
    float depth = depthOf(frame, s.position);
    n.depth = mirror || toonShaded(frame, vis.x) ? -depth : depth;
    n.reactive = turnedReflection(frame, pixel, s.position, m);
    return n;
}

void writeNative(uint2 pixel, NativeSurface n)
{
    gStorageTextures[gParams.normal][pixel] = float4(n.normal, 0.0);
    float3 minTint = n.depth == 0.0 ? float3(0.0) : float3(kLeastTint);
    gStorageTextures[gParams.tint][pixel] = float4(clamp(n.tint, minTint, float3(6e4)), 1.0);
    gStorageTextures[gParams.motion][pixel] = float4(n.motion, n.reactive);
    gStorageTextures[gParams.depth][pixel] = float4(n.depth);
}

bool behindGlass(uint2 pixel)
{
    return gParams.glass != kNoSignal && gStorageTexturesUint[gParams.glass][pixel].x != kInvalidInstance;
}

// The light of a network is blurred by about a texel: native pixels within which a texel holds that of other surfaces.
static const float kBlurredTexels = 1.4;
// How far inverse distances may bend within those: a share of them. Those of a plane are linear in the image.
static const float kMostBend = 0.01;

// As the depth buffer has it, and negative with NativeParams::depth.
float inverseDepth(int2 pixel)
{
    float d = gStorageTextures[gParams.depth][pixel].x;
    return d != 0.0 ? 1.0 / d : 0.0;
}

// Whether the light around native `pixel` is all of one surface.
bool apartFromOthers(uint2 pixel)
{
    uint vis = gStorageTexturesUint[gParams.visibility][pixel].x;
    int2 last = int2(gParams.frame.extent) - 1;
    float d = inverseDepth(int2(pixel));
    int reach = int(round(kBlurredTexels * gParams.texel));
    static const int2 kWays[] = {int2(1, 0), int2(0, 1), int2(1, 1), int2(1, -1)};
    for (int i = 0; i < 4; ++i)
    {
        int2 by = i < 2 ? kWays[i] * reach : kWays[i] * ((reach * 3 + 2) / 4);
        int2 a = clamp(int2(pixel) + by, int2(0), last);
        int2 b = clamp(int2(pixel) - by, int2(0), last);
        if (abs(inverseDepth(a) + inverseDepth(b) - 2.0 * d) > kMostBend * abs(d) ||
            gStorageTexturesUint[gParams.visibility][a].x != vis || gStorageTexturesUint[gParams.visibility][b].x != vis)
        {
            return false;
        }
    }
    return true;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void nativeSurfaceMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent))
    {
        return;
    }
    NativeSurface n = {};
    uint2 vis = gStorageTexturesUint[gParams.visibility][pixel].xy;
    if (behindGlass(pixel))
    {
        n.normal = -cameraRay(frame, float2(pixel) + 0.5);
        n.depth = -linearFromDepth(frame, gSampledTextures[gParams.raster].Load(int3(pixel, 0)).x);
    }
    else if (vis.x == kInvalidInstance)
    {
        n = skySurface(frame, pixel);
    }
    else
    {
        n = opaqueSurface(frame, vis, pixel);
    }
    writeNative(pixel, n);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void nativeMirrorsMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent) || gStorageTextures[gParams.depth][pixel].x >= 0.0 || behindGlass(pixel))
    {
        return;
    }
    uint2 vis = gStorageTexturesUint[gParams.visibility][pixel].xy;
    Surface s = visBufferSurface(frame, vis, pixel);
    MaterialSample m = evaluateMaterial(frame, s, 0.0);
    MirrorImage image;
    if (!flatMirror(s, m) || !mirrorImage(frame, pixel, vis.x, s, m, 0.0, image))
    {
        return;
    }
    NativeSurface n;
    n.normal = image.geometric;
    n.tint = tintOf(frame, pixel, image.position, image.material, image.mirror.share);
    n.motion = image.motion;
    n.depth = depthOf(frame, image.position);
    n.reactive = 0.0;
    writeNative(pixel, n);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void nativeEdgesMain(uint3 id : SV_DispatchThreadID)
{
    if (all(id.xy < gParams.frame.extent) && apartFromOthers(id.xy))
    {
        gStorageTextures[gParams.normal][id.xy] = float4(gStorageTextures[gParams.normal][id.xy].xyz, 1.0);
    }
}

// The point of the camera ray through raster position `raster` at `depth` along the view.
float3 pointAt(FrameConstants* frame, float2 raster, float depth)
{
    if (orthographic(frame))
    {
        return cameraRayOrigin(frame, raster) + cameraRay(frame, raster) * depth;
    }
    float2 ndc = raster / float2(frame.extent) * 2.0 - 1.0;
    float4 near = mul(frame.inverseViewProjection, float4(ndc, 1.0, 1.0));
    return near.xyz / near.w * (depth / -frame.frustumPlanes[4].w);
}

// How far native pixels may lie from the plane of another to be of its surface: shares of their distance.
static const float kSamePlane = 0.006;
static const float kNormalPower = 32.0; // A surface that bends shows other light: that of a rim is not that of a wall.
// The share of light that other surfaces may have touched, and of that of others: for where there is nothing else.
static const float kTouchedShare = 0.02;
static const float kOtherShare = 1e-4;

// The light of the network at native `pixel`, of depth `depth` and normal `normal`, from the texels around it that
// show the same surface. Across an edge it would put the light of a bright wall on the pixels of what stands before
// it, and the dark of that on the wall, as a thin line on both sides. So would the texels beside an edge, in which the
// network blurs the two: there the light comes from farther inside the surface.
float3 lightOn(FrameConstants* frame, uint2 pixel, float3 normal, float depth)
{
    Texture2D<float4> light = gSampledTextures[gParams.light];
    uint2 size;
    light.GetDimensions(size.x, size.y);
    float2 perTexel = float2(frame.extent) / float2(size);
    float2 t = (float2(pixel) + 0.5) / perTexel - 0.5;
    float3 centre = pointAt(frame, float2(pixel) + 0.5, abs(depth));
    uint ownVis = gStorageTexturesUint[gParams.visibility][pixel].x;
    float3 bestResult = float3(0.0);
    bool foundClean = false;
    for (int reach = 1; reach <= 2; ++reach)
    {
        float3 sum = float3(0.0);
        float weights = 0.0;
        float worst = 1.0;
        bool hasClean = false;
        for (int i = 0; i < 4 * reach * reach; ++i)
        {
            int2 texel = clamp(int2(floor(t)) + 1 - reach + int2(i % (2 * reach), i / (2 * reach)), int2(0), int2(size) - 1);
            uint2 at = min(uint2((float2(texel) + 0.5) * perTexel), frame.extent - 1);
            float d = gStorageTextures[gParams.depth][at].x;
            float4 n = gStorageTextures[gParams.normal][at];
            bool same = depth == d;
            if (depth != 0.0 && d != 0.0)
            {
                float3 apart = pointAt(frame, float2(at) + 0.5, abs(d)) - centre;
                // At grazing silhouettes normal is nearly perpendicular to view, so dot(apart, normal) alone
                // misses depth jumps to a background wall behind a curved metal rim or antenna.
                bool sameInstance = gStorageTexturesUint[gParams.visibility][at].x == ownVis;
                same = abs(dot(apart, normal)) < kSamePlane * abs(depth) &&
                       (sameInstance || abs(abs(d) - abs(depth)) < 0.05 * abs(depth)) && (d < 0.0) == (depth < 0.0);
            }
            float aligned = depth != 0.0 ? pow(max(dot(n.xyz, normal), 0.0), kNormalPower) : 1.0;
            // Same-surface texels (even touched or sharply curved, such as thin chrome tubes) must always outweigh
            // wrong-surface background texels.
            float baseShare = !same ? kOtherShare : (n.w > 0.0 ? 1.0 : kTouchedShare);
            float share = !same ? kOtherShare : baseShare * lerp(0.05, 1.0, aligned);
            worst = min(worst, baseShare);
            hasClean = hasClean || (same && n.w > 0.0);
            float2 b = max(1.0 - abs(float2(texel) - t) / float(reach), 0.0);
            float w = b.x * b.y * share;
            sum += light.Load(int3(texel, 0)).rgb * w;
            weights += w;
        }
        float3 candidate = sum / max(weights, 1e-12);
        if (reach == 1 || (hasClean && !foundClean))
        {
            bestResult = candidate;
            foundClean = hasClean;
        }
        if (worst == 1.0)
        {
            break;
        }
    }
    return bestResult;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void nativeComposeMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent))
    {
        return;
    }
    float depth = gStorageTextures[gParams.depth][pixel].x;
    float3 normal = gStorageTextures[gParams.normal][pixel].xyz;
    // The internal pixel whose sample is nearest.
    float2 scale = float2(frame.extent) / float2(gParams.lightExtent);
    uint2 near = uint2(clamp(int2(floor((float2(pixel) + 0.5 + frame.jitter) / scale - gParams.lightJitter)), int2(0),
                             int2(gParams.lightExtent) - 1));
    float3 tint = gStorageTextures[gParams.tint][pixel].rgb;
    bool blends = gParams.blended != kNoSignal && gStorageTextures[gParams.blended][near].a > 0.0;
    if (depth == 0.0 && !blends && (frame.flags & kFrameLightShafts) == 0)
    {
        gStorageTextures[gParams.output][pixel] = float4(min(tint, float3(6e4)), 1.0);
        return;
    }
    float3 light = gParams.upscaled != 0 ? lightOn(frame, pixel, normal, depth)
                                         : gStorageTextures[gParams.color][near].rgb;
    if (depth < 0.0 || blends)
    {
        tint = tintFromHistory(gStorageTextures[gParams.tintHistory][pixel].rgb);
        float4 motion = gStorageTextures[gParams.motion][pixel];
        motion = float4(gStorageTextures[gParams.networkMotion][near].xy * scale, 0.0,
                        max(motion.w, gStorageTextures[gParams.reactive][near].x));
        gStorageTextures[gParams.motion][pixel] = motion;
    }
    gStorageTextures[gParams.output][pixel] = float4(min(max(light, float3(0.0)) * tint, float3(6e4)), 1.0);
}
