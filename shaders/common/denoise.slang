// SPDX-License-Identifier: Apache-2.0
// Shared pieces of the engine denoiser (docs/rendering.md §6.2): the current and previous-frame
// guide surfaces, the history tap test, the surface and virtual-point reprojections of dn_temporal,
// and the geometry guides of dn_atrous.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/geometry.slang";
import "common/restir_di.slang";
import "common/signals.slang";

static const float kDnPlaneThreshold = 0.01;   // |n_prev · (p − p_prev)| < 0.01 · depth
static const float kDnCosNormal = 0.906307787; // cos 25°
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

bool sameSurface(DnSurface current, DnSurface previous)
{
    float depth = length(current.position);
    return previous.valid && previous.instance == current.instance &&
           abs(dot(previous.normal, current.position - previous.position)) < kDnPlaneThreshold * depth &&
           dot(previous.normal, current.normal) > kDnCosNormal;
}

// Bilinear history taps around `prevPixel` (continuous pixel coordinates), keeping only taps that
// pass sameSurface; weights are renormalized over the valid taps. `count` is 0 without history.
struct DnTaps
{
    uint2 pixel[4];
    float weight[4];
    uint count;
};

DnTaps historyTaps(FrameConstants* frame, DiHistory* surfaces, uint guide, DnSurface current, float2 prevPixel)
{
    DnTaps t;
    t.count = 0;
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
        if (!sameSurface(current, previousSurface(frame, surfaces, guide, uint2(q))))
        {
            continue;
        }
        t.weight[i] = w;
        total += w;
        ++t.count;
    }
    for (uint i = 0; i < 4; ++i)
    {
        t.weight[i] = total > 0.0 ? t.weight[i] / total : 0.0;
    }
    return t;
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

// The previous-frame pixel of the virtual point behind a reflector at hit distance `hd`
// (§6.2: normalize(x) · (‖x‖ + hd), camera-relative), or an off-screen position when it was
// behind the previous camera.
float2 virtualPrevPixel(FrameConstants* frame, float3 position, float hd)
{
    float3 virtualPoint = normalize(position) * (length(position) + hd);
    float4 clip = mul(frame.prevViewProjection, float4(virtualPoint, 1.0));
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

// Smooth reflectors use the virtual point. Fade it out with roughness or inconsistent
// parallax, and budget fewer frames when parallax is large compared to the lobe footprint.
// Keep the strict mirror rejection: a surface fallback ghosts moving reflected objects.
float2 specularPrevPixel(FrameConstants* frame, DiHistory* surfaces, float2 surfacePixel, float2 unjitter,
                         uint previousHd, DnSurface current, float hd, out float maxLength)
{
    float r = current.roughness;
    bool mirror = r < kMirrorRoughness;
    float depth = length(current.position);
    float fraction = reflectionFraction(hd, depth);
    float wVirtual = 1.0 - smoothstep(0.2, kDnGlossyLimit, r);
    maxLength = 32.0;
    if (wVirtual <= 0.0)
    {
        return surfacePixel;
    }
    float2 virtualPixel = virtualPrevPixel(frame, current.position, hd) - unjitter;
    float2 offset = virtualPixel - surfacePixel;
    float radius = max(1.0, length(frame.viewProjection[1].xyz) * 0.5 * float(frame.prevInternalExtent.y) *
                             fraction * r * r);
    float travel = length(offset);
    maxLength = mirror ? 6.0 : lerp(6.0 + 20.0 * r, 64.0, rcp(1.0 + 4.0 * travel / radius));
    // The histories live on the unjittered grid. Avoid a bilinear resample for numerical
    // subpixel differences; still validate mirror hit changes, even for a static camera.
    if (!mirror && travel < 0.01)
    {
        return surfacePixel;
    }
    float2 rejected = mirror ? float2(-1.0) : surfacePixel;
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
        return abs(hd - hdThere) > kDnVirtualHitTolerance * hd ? rejected : virtualPixel;
    }
    float previousFraction = reflectionFraction(hdThere, depth);
    float confidence = 1.0 - smoothstep(0.04, 0.20, abs(previousFraction - fraction));
    return surfacePixel + offset * (wVirtual * confidence);
}

// Projected size in pixels of a length `size` at view distance `depth`. Row 1 of the view-projection
// is the projection's y scale times an orthonormal view row, so its length is that scale.
float projectedPixels(FrameConstants* frame, float size, float depth)
{
    float scale = length(frame.viewProjection[1].xyz);
    return size * scale * 0.5 * float(frame.extent.y) / max(depth, 1e-4);
}
