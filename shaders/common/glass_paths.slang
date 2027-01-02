// SPDX-License-Identifier: Apache-2.0
// What the chains of translucent.slang end on or pass (docs/rendering.md §6.4, §9.2): the surface that the opaque
// image of the frame shows, the interface that mirrors a lamp on the way, and the highlight of a lamp in curved glass.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/material.slang";
import "common/path.slang";

// How far the surface of the opaque image may lie from a path's end that takes its light there: pixels of the
// frame at that distance, and shares of the distance from the camera.
static const float kSeenPixels = 4.0;
static const float kSeenShare = 0.002;
// How much of its light such a surface may reflect as a mirror does, where the path meets it from another side than
// the camera (the cosine between them): a floor towards the sun shines for the camera, not for what lies above it.
static const float kSeenMirror = 0.05;
static const float kSeenAligned = 0.99;

struct OpaqueImage
{
    FrameConstants* frame; // Of the whole frame; null: the paths light their ends themselves.
    uint visibility;       // Storage slot.
};

// Whether the camera sees the surface at `y` in the opaque image of the whole frame, and at which pixel. The light
// there is filtered, of the full resolution and of this frame; a path that ends there needs no light of its own.
bool seenInFrame(OpaqueImage image, PathVertex y, out float2 place)
{
    FrameConstants* whole = image.frame;
    float4 clip = mul(whole.viewProjection, float4(y.position, 1.0));
    place = (clip.xy / clip.w * 0.5 + 0.5) * float2(whole.extent);
    if (clip.w <= 0.0 || any(place < 0.0) || any(place >= float2(whole.extent)))
    {
        return false;
    }
    float3 toCamera = directionToViewer(whole, y.position);
    float3 specular = specularAlbedo(y.lobes, max(dot(y.material.normal, toCamera), kBsdfMinCos));
    if (dot(toCamera, y.v) < kSeenAligned &&
        luminance(specular) > kSeenMirror * luminance(specular + diffuseAlbedo(y.lobes)))
    {
        return false;
    }
    uint2 pixel = uint2(place);
    uint2 vis = gStorageTexturesUint[image.visibility][pixel].xy;
    if (vis.x == kInvalidInstance)
    {
        return false;
    }
    Surface s = visBufferSurface(whole, vis, pixel);
    float distance = length(y.position);
    float tolerance = kSeenPixels * pixelSizeAt(whole, place, y.position) + kSeenShare * distance;
    float3 apart = s.position - y.position;
    // Along the surface a grazing view spreads a pixel over a longer stretch.
    float slant = max(abs(dot(y.geometric, y.position)) / max(distance, 1e-6), 0.05);
    return dot(s.geometricNormal, y.geometric) > 0.5 && abs(dot(apart, y.geometric)) < tolerance &&
           length(apart) < tolerance / slant;
}

// The same for a path that leaves the scene.
bool skyInFrame(OpaqueImage image, float3 direction, out float2 place)
{
    FrameConstants* whole = image.frame;
    float4 clip = mul(whole.viewProjection, float4(direction, 0.0));
    float2 at = (clip.xy / clip.w * 0.5 + 0.5) * float2(whole.extent);
    bool seen = clip.w > 0.0 && all(at >= 0.0) && all(at < float2(whole.extent)) &&
                gStorageTexturesUint[image.visibility][uint2(at)].x == kInvalidInstance;
    place = seen ? at : float2(-1.0);
    return seen;
}

// Whether a path straight on from the glass at `pixel` ends on what the opaque image shows there: no more glass is
// between them, and nothing that blends.
bool nothingBehind(OpaqueImage image, float3 origin, float3 direction, uint2 pixel)
{
    FrameConstants* whole = image.frame;
    uint2 vis = gStorageTexturesUint[image.visibility][pixel].xy;
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = vis.x == kInvalidInstance ? 1e30 : length(visBufferSurface(whole, vis, pixel).position - origin);
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_FORCE_OPAQUE> query;
    query.TraceRayInline(RaytracingAccelerationStructure(whole.tlas), RAY_FLAG_NONE,
                         kTlasMaskTransmissive | kTlasMaskAlphaBlend, ray);
    query.Proceed();
    return query.CommittedStatus() == COMMITTED_NOTHING;
}

// Whether the glass at `pixel` follows the path behind it in a frame in which half of the pixels do: of each two side by
// side one, by turns, or the one of them that is glass. Each keeps its turn for two frames: by turns of one it would get
// the samples of but one half of the pixel, as the jitter goes from side to side.
bool followsGlass(FrameConstants* frame, uint visibility, uint2 pixel)
{
    uint2 other = uint2(pixel.x ^ 1, pixel.y);
    return ((pixel.x + pixel.y + frame.frameIndex / 2) & 1) == 0 || other.x >= frame.extent.x ||
           gStorageTexturesUint[visibility][other].x == kInvalidInstance;
}

// The pixel left, right, above or below `pixel`; itself beyond the image.
uint2 besideGlass(FrameConstants* frame, uint2 pixel, uint i)
{
    int2 p = int2(pixel) + (i < 2 ? int2(int(i) * 2 - 1, 0) : int2(0, int(i) * 2 - 5));
    return all(p >= 0) && all(p < int2(frame.extent)) ? uint2(p) : pixel;
}

// Where a path that goes through all interfaces could have been reflected: one of them, picked in proportion to the
// light it sends on, which therefore always counts the same, `sum`. A lamp inside a room is a hundred times brighter
// than what it lights, and glasses get as much light from its images in their walls as from what is behind them.
struct Glint
{
    float3 origin;
    float3 direction;
    float3 throughput; // Up to the interface.
    bool filled;
    MaterialSample volume;
    float sum;
    float3 position;
    float3 geometric;
    float3 normal;
    float3 v;
    float vertexScale;
    float ior;
    float reflectance;
};

// A pixel of a small or distant glass shows the lamps mirrored by all the normals within it: each of the exact
// reflections that the frames take finds a lamp in one of hundreds, a dot. Over the pixel they are the reflection of a
// rough surface, whose lamps light sampling finds in every frame (Tokuyoshi and Kaplanyan 2019).
static const float kHighlightAlpha = 0.02; // From which on; below it most lamps are larger than the lobe.
static const float kMaxHighlightAlpha = 0.42;
static const uint kHighlightCandidates = 4; // Highlights run per traced pixel in glass_quick.

// The reflection lobe of the dielectric interface at `x` alone, of GGX roughness `alpha`.
void setHighlight(FrameConstants* frame, inout PathVertex x, float ior, float alpha)
{
    float3 normal = x.material.normal;
    x.material = (MaterialSample)0;
    setExtensionDefaults(x.material);
    x.material.normal = normal;
    x.material.clearcoatNormal = normal;
    x.material.specular = 1.0;
    x.material.ior = ior;
    x.material.roughness = sqrt(alpha);
    x.lobes = decompose(frame.bsdfLuts, x.material, x.v, false);
}
