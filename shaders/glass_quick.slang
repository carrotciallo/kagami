// SPDX-License-Identifier: Apache-2.0
// The refraction of the nearest smooth glass of each pixel (docs/rendering.md §9.2): the path that goes through every
// interface, to what the opaque image shows or, in glassShadeMain, to a surface that it lights. Rough or coated
// glass, blended surfaces and the like are glassRefractionMain's (common/ray_queue.slang).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/environment.slang";
import "common/geometry.slang";
import "common/glass_paths.slang";
import "common/octahedral.slang";
import "common/path.slang";
import "common/random.slang";
import "common/ray_queue.slang";
import "common/ris_direct.slang";
import "common/sampling.slang";
import "common/signals.slang";
import "common/smooth_glass.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<TranslucentResolveParams> gParams;

static const uint kMostInterfaces = 8;

// The end of a path, for glassShadeMain, in the texels that take its place afterwards: whole numbers that a float holds.
float2 packEnd(TraceHit hit, float3 direction, out float2 rest)
{
    uint2 b = uint2(saturate(hit.barycentrics) * 4095.0 + 0.5);
    uint d = packOctahedral(direction); // Of the 16 bits of each half the upper 12.
    rest = float2(float(b.x | (b.y << 12)), float(((d >> 4) & 0xFFFu) | ((d >> 20) << 12)));
    return float2(float(hit.instance), float(hit.primitive));
}

TraceHit unpackEnd(float4 end, out float3 direction)
{
    uint b = uint(end.z);
    uint d = uint(end.w);
    TraceHit hit;
    hit.instance = uint(end.x);
    hit.primitive = uint(end.y);
    hit.barycentrics = float2(float(b & 0xFFFu), float(b >> 12)) / 4095.0;
    hit.distance = 0.0;
    direction = unpackOctahedral(((d & 0xFFFu) << 4) | ((d >> 12) << 20));
    return hit;
}

// The refraction at `pixel`, and the kernel that finishes it.
Tier refraction(FrameConstants* frame, uint2 pixel)
{
    uint2 vis = gStorageTexturesUint[gParams.visibility][pixel].xy;
    Surface first = visBufferSurface(frame, vis, pixel);
    Glass glass;
    if (kindOf(frame, first, glass) != Kind.Glass || (frame.flags & kFrameIndirectLighting) == 0)
    {
        return Tier.Full;
    }
    float3 v = directionToViewer(frame, first.position);
    glass.normal = dot(glass.normal, v) > kBsdfMinCos ? glass.normal : first.geometricNormal;
    float nv = dot(glass.normal, v);
    float reflected = nv > kBsdfMinCos ? fresnelDielectric(nv, glass.ior) * glass.transmission : 1.0;
    OpaqueImage image = { frame, gParams.opaque };
    float3 sum = float3(0.0);
    float3 mirrored = float3(0.0);
    float3 through = float3(0.0);
    float2 place = float2(-1.0);
    float3 shown = float3(1.0);
    float2 end = float2(viewDistance(frame, first.position), 1.0);
    Tier tier = Tier.Quick;
    // The lamps that it mirrors, unless it is so curved that their light is a highlight (glassReflectionMain).
    float3 away = reflect(-v, glass.normal);
    bool mirrorsLamps = nv > kBsdfMinCos && sqrt(first.normalTurn / kPi) < kHighlightAlpha &&
                   dot(away, first.geometricNormal) > 0.0;
    Path path = {};
    path.direction = -v;
    path.throughput = float3(1.0);
    if (mirrorsLamps)
    {
        path.origin = offsetRayOrigin(first.position, first.geometricNormal, first.vertexScale);
        path.direction = away;
    }
    else
    {
        cross(first, glass, path, 1.0);
    }
    [loop]
    for (uint i = mirrorsLamps ? 0 : 1; i <= kMostInterfaces + 1; ++i)
    {
        bool lamps = i == 0;
        uint mask = i > kMostInterfaces ? kRayMaskAll & ~kTlasMaskTransmissive : kRayMaskAll;
        TraceHit hit;
        bool found = traceClosest(frame, rayFrom(path.origin, path.direction), mask, 0.0, hit);
        PathVertex y = {};
        y.distance = hit.distance;
        Surface s = {};
        Kind kind = Kind.Opaque;
        Glass next = {};
        if (found)
        {
            s = surfaceAt(frame, hit, path.direction);
            kind = kindOf(frame, s, next);
            if (kind == Kind.Opaque)
            {
                y = vertexAt(frame, hit, path.direction, 0.0);
            }
        }
        if (lamps)
        {
            mirrored = reflected * mirrorEmission(frame, path.origin, path.direction, found, y, 0.0);
            sum += mirrored;
            path.direction = -v;
            cross(first, glass, path, 1.0);
            continue;
        }
        if (kind == Kind.Other)
        {
            return Tier.Full;
        }
        if (kind == Kind.Opaque ? found && path.filled : next.filled && !s.frontFace)
        {
            path.throughput *= absorbed(frame, kind == Kind.Opaque ? path.volume : s.material, hit.distance);
        }
        if (kind == Kind.Opaque &&
            (found ? seenInFrame(image, y, place) : skyInFrame(image, path.direction, place)))
        {
            through = path.throughput;
            break;
        }
        place = float2(-1.0);
        sum += path.throughput * mirrorEmission(frame, path.origin, path.direction, found, y, 0.0);
        if (!found)
        {
            shown = path.throughput *
                    shineTint(float4(environmentRadiance(frame, path.direction) * frame.exposure, 0.0));
            break;
        }
        if (kind == Kind.Glass)
        {
            cross(s, next, path, 1.0);
            shown = path.throughput; // For the last interface: black, in its tint.
            continue;
        }
        // Of a surface seen this sharply the cells of the radiance cache would show, and flicker.
        tier = Tier.Shade;
        shown = path.throughput;
        place = packEnd(hit, path.direction, end);
        break;
    }
    bool shows = any(through > 0.0);
    gStorageTextures[gParams.guide][pixel] = float4(glass.normal, 0.0);
    gStorageTextures[gParams.mirrored][pixel] = float4(min(mirrored * frame.exposure, float3(6e4)), 1.0);
    gStorageTextures[gParams.through][pixel] = float4(min(shows ? through : shown, float3(6e4)), reflected);
    gStorageTextures[gParams.place][pixel] = float4(place, end);
    gStorageTextures[gParams.translucent][pixel] =
        all(isfinite(sum)) ? float4(min(max(sum, float3(0.0)) * frame.exposure, float3(6e4)), 1.0) : float4(0.0);
    return tier;
}

bool isGlass(uint2 pixel)
{
    return gStorageTexturesUint[gParams.visibility][pixel].x != kInvalidInstance;
}

void clear(uint2 pixel)
{
    gStorageTextures[gParams.translucent][pixel] = float4(0.0);
    gStorageTextures[gParams.through][pixel] = float4(0.0);
    gStorageTextures[gParams.place][pixel] = float4(-1.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void glassQuickMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    uint2 pixel = uint2(id.x * gParams.stride, id.y);
    if (any(pixel >= frame.extent))
    {
        return;
    }
    bool follows = isGlass(pixel);
    if (!follows)
    {
        clear(pixel);
    }
    uint2 other = uint2(pixel.x + 1, pixel.y);
    if (gParams.stride == 2 && other.x < frame.extent.x)
    {
        if (!isGlass(other))
        {
            clear(other);
        }
        else if (!follows || followsGlass(frame, gParams.visibility, other))
        {
            pixel = other;
            follows = true;
        }
    }
    if (!follows)
    {
        return;
    }
    Tier tier = refraction(frame, pixel);
    if (tier != Tier.Quick)
    {
        enqueue(gParams.queue, tier, pixel);
    }
}

[shader("compute")]
[numthreads(64, 1, 1)]
void glassShadeMain(uint3 id : SV_DispatchThreadID)
{
    uint2 pixel;
    if (!dequeue(gParams.queue, Tier.Shade, id.x, pixel))
    {
        return;
    }
    FrameConstants* frame = gParams.frame;
    float3 direction;
    TraceHit hit = unpackEnd(gStorageTextures[gParams.place][pixel], direction);
    PathVertex y = vertexAt(frame, hit, direction, 0.0);
    Random random = Random(pixel, frame.frameIndex, kRandomGlassRefraction);
    float3 base = directLightingOn(frame) || y.lightProxy ? float3(0.0) : y.material.emission;
    float3 light = shadeVertex(frame, gParams.tiles, y, base, true, false, random) * frame.exposure;
    float4 through = gStorageTextures[gParams.through][pixel];
    if (all(isfinite(light)))
    {
        float4 layer = gStorageTextures[gParams.translucent][pixel];
        gStorageTextures[gParams.translucent][pixel] = float4(min(layer.rgb + through.rgb * light, float3(6e4)), 1.0);
    }
    float3 shown = y.material.baseColor + shineTint(float4(y.material.emission * frame.exposure, 0.0));
    gStorageTextures[gParams.through][pixel] = float4(min(through.rgb * shown, float3(6e4)), through.a);
    uint2 vis = gStorageTexturesUint[gParams.visibility][pixel].xy;
    gStorageTextures[gParams.place][pixel] =
        float4(float2(-1.0), viewDistance(frame, visBufferSurface(frame, vis, pixel).position), 1.0);
}
