// SPDX-License-Identifier: Apache-2.0
// Shared pieces of the engine denoiser (docs/rendering.md §6.2): the current and previous-frame
// guide surfaces, the history tap test, the surface and virtual-point reprojections of dn_temporal,
// and the geometry guides of dn_atrous.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/restir_di.slang";
import "common/signals.slang";

static const float kDnPlaneThreshold = 0.01;   // |n_prev · (p − p_prev)| < 0.01 · depth
static const float kDnCosNormal = 0.906307787; // cos 25°
// Of a history on the lighting grid where nothing else has one (standsIn).
static const float kDnCosStandIn = 0.75;
static const float kDnRoughnessStandIn = 0.1;
static const float kDnCosVirtualNormal = 0.965925826; // cos 15°
static const float kDnVirtualHitTolerance = 0.1;
static const float kDnGlossyLimit = 0.6; // End of virtual reprojection and recurrent specular blur.

struct DnSurface
{
    bool valid;
    float3 position; // Camera-relative, current camera.
    float3 normal;
    float roughness;
    uint instance;
};

// The G-buffer surface at `pixel`, without its instance id.
DnSurface currentGeometry(GBufferSlots gbuffer, uint2 pixel)
{
    DnSurface s;
    float4 position = gStorageTextures[gbuffer.position][pixel];
    float4 normal = gStorageTextures[gbuffer.normal][pixel];
    s.valid = position.w > 0.0;
    s.position = position.xyz;
    s.normal = normal.xyz;
    s.roughness = normal.w;
    s.instance = kInvalidInstance;
    return s;
}

// What dn_atrous knows of a pixel besides its signals, in 8 bytes: its five passes read little but memory, and the
// G-buffer and the hit distances were 32 bytes of it.
struct FilterGuide
{
    bool valid;
    float distance; // From cameraRayOrigin along the camera ray, to 0.02 %.
    float3 normal;
    float roughness;
    float diffuseRadius;  // Pixels, rounded down to a power of 2 from 1 to 128.
    float specularRadius; // Pixels, from 1 to 89, to 8 %.
};

static const float kGuideDistances = 65534.0 / 30.0; // Per octave, from 2^-10 to 2^20.
static const float kGuideRadii = 31.0 / 6.5;         // Per octave of specularRadius.

uint2 packFilterGuide(FilterGuide g)
{
    uint distance = uint(round(clamp((log2(g.distance) + 10.0) * kGuideDistances, 0.0, 65534.0))) + 1;
    uint diffuse = uint(clamp(log2(g.diffuseRadius), 0.0, 7.0));
    uint specular = uint(round(clamp(log2(g.specularRadius) * kGuideRadii, 0.0, 31.0)));
    uint roughness = uint(round(saturate(g.roughness) * 255.0));
    return uint2(packOctahedral(g.normal), distance | (roughness << 16) | (diffuse << 24) | (specular << 27));
}

// 0 stands for a pixel without a surface.
FilterGuide unpackFilterGuide(uint2 packed)
{
    FilterGuide g;
    g.valid = packed.y != 0;
    g.distance = exp2(float((packed.y & 0xFFFF) - 1) / kGuideDistances - 10.0);
    g.normal = unpackOctahedral(packed.x);
    g.roughness = float((packed.y >> 16) & 0xFF) / 255.0;
    g.diffuseRadius = float(1u << ((packed.y >> 24) & 7));
    g.specularRadius = exp2(float(packed.y >> 27) / kGuideRadii);
    return g;
}

DnSurface currentSurface(GBufferSlots gbuffer, uint visibility, uint2 pixel)
{
    DnSurface s = currentGeometry(gbuffer, pixel);
    s.instance = gStorageTexturesUint[visibility][pixel].x;
    return s;
}

// The surface the previous frame wrote at `pixel`, rebased to the current camera.
DnSurface previousSurface(FrameConstants* frame, DiHistory* surfaces, uint guide, uint2 pixel)
{
    DiSurface packed = surfaces[pixel.y * frame.prevInternalExtent.x + pixel.x].surface;
    DnSurface s;
    s.valid = (packed.material & (1u << 24)) != 0;
    s.position = packed.position + frame.prevOriginDelta;
    s.normal = unpackOctahedral(packed.normal);
    s.roughness = float(packed.material & 0xFFFF) / 65535.0;
    s.instance = gStorageTexturesUint[guide][pixel].x;
    return s;
}

bool samePlane(FrameConstants* frame, DnSurface current, DnSurface previous, float minCosine)
{
    float depth = footprintDistance(frame, current.position);
    return previous.valid &&
           abs(dot(previous.normal, current.position - previous.position)) < kDnPlaneThreshold * depth &&
           dot(previous.normal, current.normal) > minCosine;
}

bool sameSurface(FrameConstants* frame, DnSurface current, DnSurface previous)
{
    return previous.instance == current.instance && samePlane(frame, current, previous, kDnCosNormal);
}

// Whether the light of `previous` may stand in for that of `current`, which has none: a part of the instance that is
// turned further, or one like it of another instance. Where two of them coincide, each frame's jitter shows the other
// one, and a whole wall flickered.
bool standsIn(FrameConstants* frame, DnSurface current, DnSurface previous)
{
    bool own = previous.instance == current.instance;
    return (own || abs(previous.roughness - current.roughness) < kDnRoughnessStandIn) &&
           samePlane(frame, current, previous, own ? kDnCosStandIn : kDnCosNormal);
}

// Where `s` was in the previous frame, relative to the current camera, if its instance moves as a rigid body. Without
// this, what came towards the camera by more than kDnPlaneThreshold per frame had no history at all.
DnSurface beforeMotion(FrameConstants* frame, DnSurface s)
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

// Bilinear history taps around `prevPixel` (continuous pixel coordinates), keeping only taps that
// pass sameSurface; weights are renormalized over the valid taps. `count` is 0 without history. On a lighting
// grid, whose pixels at an outline show the surfaces there in turn, those around them stand in, at last
// by standsIn.
struct DnTaps
{
    uint2 pixel[4];
    float weight[4];
    uint count;
    float coverage; // Bilinear weight of the valid taps before renormalization.
};

DnTaps historyTaps(FrameConstants* frame, DiHistory* surfaces, uint guide, DnSurface current, float2 prevPixel)
{
    DnTaps t;
    t.count = 0;
    DnSurface before = beforeMotion(frame, current);
    float2 p = prevPixel - 0.5;
    int2 base = int2(floor(p));
    float2 f = p - float2(base);
    float total = 0.0;
    for (uint i = 0; i < 4; ++i)
    {
        int2 q = base + int2(i & 1, i >> 1);
        float w = ((i & 1) != 0 ? f.x : 1.0 - f.x) * ((i >> 1) != 0 ? f.y : 1.0 - f.y);
        t.pixel[i] = uint2(max(q, int2(0)));
        t.weight[i] = 0.0;
        if (any(q < 0) || any(q >= int2(frame.prevInternalExtent)) || w <= 0.0)
        {
            continue;
        }
        if (!sameSurface(frame, before, previousSurface(frame, surfaces, guide, uint2(q))))
        {
            continue;
        }
        t.weight[i] = w;
        total += w;
        ++t.count;
    }
    if (total <= 0.0 && (frame.flags & kFrameLightingGrid) != 0)
    {
        int2 middle = int2(floor(prevPixel));
        for (uint i = 0; i < 18 && (t.count == 0 || (i % 9 > 0 && t.count < 4)); ++i)
        {
            int2 q = middle + int2(int(i % 3), int(i / 3 % 3)) - 1;
            if (i == 4 || any(q < 0) || any(q >= int2(frame.prevInternalExtent)))
            {
                continue;
            }
            DnSurface there = previousSurface(frame, surfaces, guide, uint2(q));
            if (i < 9 ? sameSurface(frame, before, there) : standsIn(frame, before, there))
            {
                t.pixel[t.count] = uint2(q);
                t.weight[t.count] = 1.0;
                total += 1.0;
                ++t.count;
            }
        }
    }
    t.coverage = total;
    for (uint i = 0; i < 4; ++i)
    {
        t.weight[i] = total > 0.0 ? t.weight[i] / total : 0.0;
    }
    return t;
}

// Whether `pixel` shows the image in a mirror more than the mirror itself, from its demodulation factors.
bool showsImage(uint diffuseAlbedo, uint specularAlbedo, uint2 pixel, float roughness)
{
    return roughness < kMirrorRoughness && luminance(gStorageTextures[specularAlbedo][pixel].rgb) >
                                               luminance(gStorageTextures[diffuseAlbedo][pixel].rgb);
}

// Whether a mirror showed at hit distance `there` what it shows at `hd` now.
bool sameImage(float hd, float there)
{
    return abs(hd - there) <= kDnVirtualHitTolerance * hd;
}

float4 fetchTaps(uint texture, DnTaps t)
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

// The previous-frame pixel of the virtual point behind a reflector at hit distance `hd` (§6.2:
// normalize(x) · (‖x‖ + hd), camera-relative), whose previous position is `motion` away from this
// frame's, or an off-screen position when it was behind the previous camera.
float2 virtualPrevPixel(FrameConstants* frame, float3 position, float hd, float3 motion)
{
    float3 virtualPoint = orthographic(frame) ? position - frame.eye.xyz * hd
                                              : normalize(position) * (length(position) + hd);
    float4 clip = mul(frame.prevViewProjection, float4(virtualPoint + motion, 1.0));
    if (clip.w <= 0.0)
    {
        return float2(-1.0);
    }
    return previousRaster(frame, clip.xy / clip.w * 0.5 + 0.5);
}

// Filter parallax rather than metres: a single sky miss (1e4 m) must not drag a nearby
// reflection to infinity. Keep the stored guide in metres for the other passes.
float reflectionFraction(float hd, float depth)
{
    return hd / (hd + depth);
}

// Distance behind the surface at `pixel` of the image of a point `hd` away from it. A flat mirror
// shows it at `hd`, a convex one nearer, by the mirror equation 1 / image = 1 / hd + 2 * curvature:
// taken as flat, a sphere smeared every light it reflects along the camera's motion. The curvature
// is the mean over the direct neighbors of how fast the normal turns towards them. Concave surfaces
// count as flat, as their image can lie anywhere up to infinity.
float imageDistance(FrameConstants* frame, GBufferSlots gbuffer, uint2 pixel, DnSurface current, float hd)
{
    static const int2 kNeighbors[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
    float curvature = 0.0;
    float count = 0.0;
    for (uint i = 0; i < 4; ++i)
    {
        int2 q = int2(pixel) + kNeighbors[i];
        if (any(q < 0) || any(q >= int2(frame.extent)))
        {
            continue;
        }
        DnSurface t = currentGeometry(gbuffer, uint2(q));
        float3 d = t.position - current.position;
        if (t.valid && dot(d, d) > 0.0 && dot(t.normal, current.normal) > kDnCosNormal)
        {
            curvature += dot(t.normal - current.normal, d) / dot(d, d);
            count += 1.0;
        }
    }
    return hd / (1.0 + 2.0 * max(curvature / max(count, 1.0), 0.0) * hd);
}

static const float kStillMirrorLength = 128.0;

// Smooth reflectors use the virtual point. Fade it out with roughness or inconsistent
// parallax. The history is as long as its image may take to drift half the lobe's footprint against
// the surface: lights at several distances share a pixel and move at different speeds, so a longer
// one smears them along the motion (docs/rendering.md §6.2).
// Keep the strict mirror rejection: a surface fallback ghosts moving reflected objects.
float2 specularPrevPixel(FrameConstants* frame, GBufferSlots gbuffer, uint2 pixel, DiHistory* surfaces,
                         float2 surfacePixel, float2 unjitter, uint previousHd, DnSurface current, float hd,
                         float3 imageMotion, out float maxLength)
{
    float r = current.roughness;
    bool mirror = r < kMirrorRoughness;
    float depth = footprintDistance(frame, current.position);
    float image = imageDistance(frame, gbuffer, pixel, current, hd);
    float fraction = reflectionFraction(image, depth);
    float wVirtual = 1.0 - smoothstep(0.2, kDnGlossyLimit, r);
    maxLength = 32.0;
    if (wVirtual <= 0.0)
    {
        return surfacePixel;
    }
    // A convex mirror shows the motion as small as the object.
    float3 motion = imageMotion * (image / max(hd, 1e-6));
    float2 virtualPixel = virtualPrevPixel(frame, current.position, image, motion) - unjitter;
    float2 offset = virtualPixel - surfacePixel;
    float radius = max(1.0, projectionScale(frame) * 0.5 * float(frame.prevInternalExtent.y) * fraction * r * r);
    float travel = length(offset);
    maxLength = mirror ? 3.0 : clamp(0.5 * radius / max(travel, 1e-3), 4.0, 64.0);
    // The histories live on the unjittered grid. Avoid a bilinear resample for numerical
    // subpixel differences; still validate mirror hit changes, even for a static camera.
    if (!mirror && travel < 0.01)
    {
        return surfacePixel;
    }
    float2 rejected = mirror ? float2(-1.0) : surfacePixel;
    // Nothing moves, the camera neither: the image rests on its pixels, and its noise averages out.
    if (mirror && (frame.flags & kFrameDynamicLighting) == 0 && all(abs(virtualPixel - (float2(pixel) + 0.5)) < 0.02))
    {
        virtualPixel = float2(pixel) + 0.5;
        maxLength = kStillMirrorLength;
    }
    int2 q = int2(floor(virtualPixel));
    if (any(q < 0) || any(q >= int2(frame.prevInternalExtent)))
    {
        return rejected;
    }
    float hdThere = gStorageTextures[previousHd][uint2(q)].w;
    float3 previousNormal = unpackOctahedral(surfaces[q.y * frame.prevInternalExtent.x + q.x].surface.normal);
    if (dot(previousNormal, current.normal) < kDnCosVirtualNormal)
    {
        return rejected;
    }
    if (mirror)
    {
        return sameImage(hd, hdThere) ? virtualPixel : rejected;
    }
    float previousFraction = reflectionFraction(hdThere, depth);
    float confidence = 1.0 - smoothstep(0.04, 0.20, abs(previousFraction - reflectionFraction(hd, depth)));
    // Falling back to surface motion drags an old reflection across a moving silhouette; shorten
    // the history when parallax disagrees.
    maxLength = lerp(1.0, maxLength, confidence);
    return surfacePixel + offset * (wVirtual * confidence);
}

// Projected size, in half heights of the image, of a length of 1 at footprintDistance 1. Row 1 of the
// view-projection is the projection's y scale times an orthonormal view row, so its length is that scale.
float projectionScale(FrameConstants* frame)
{
    return length(frame.viewProjection[1].xyz) * (orthographic(frame) ? frame.orthographicDistance : 1.0);
}

// Projected size in pixels of a length `size` at footprintDistance `depth`.
float projectedPixels(FrameConstants* frame, float size, float depth)
{
    return size * projectionScale(frame) * 0.5 * float(frame.extent.y) / max(depth, 1e-4);
}
