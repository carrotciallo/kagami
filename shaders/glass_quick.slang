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
import "common/material.slang";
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

// Emitted radiance of an opaque hit without evaluating the rest of the material or its BSDF.
float3 quickEmission(FrameConstants* frame, float3 origin, float3 direction, bool found, float distance, bool opaque,
                     Surface s)
{
    PathVertex y = {};
    y.distance = distance;
    if (found && opaque)
    {
        MaterialRecord m = frame.materials[s.material];
        y.cacheable = s.frontFace || (m.flags & kMaterialDoubleSided) != 0;
        y.lightProxy = (s.flags & kInstanceLightProxy) != 0;
        if (y.cacheable && !y.lightProxy && any(m.emissive > 0.0))
        {
            float3 e = m.emissive;
            if (m.emissiveTexture != 0)
            {
                e *= sampleTexture(m.emissiveTexture, m.sampler, s, 0.0).rgb;
            }
            y.material.emission = max(rec709ToRec2020(e), float3(0.0));
        }
    }
    return mirrorEmission(frame, origin, direction, found, y, 0.0);
}

// seenInFrame() for a plain opaque hit (kind == Kind.Opaque, no extended material) without vertexAt() or BSDF LUTs.
bool quickSeenInFrame(OpaqueImage image, Surface s, float3 v, out float2 place)
{
    FrameConstants* whole = image.frame;
    float4 clip = mul(whole.viewProjection, float4(s.position, 1.0));
    place = (clip.xy / clip.w * 0.5 + 0.5) * float2(whole.extent);
    if (clip.w <= 0.0 || any(place < 0.0) || any(place >= float2(whole.extent)))
    {
        return false;
    }
    uint2 pixel = uint2(place);
    uint2 vis = gStorageTexturesUint[image.visibility][pixel].xy;
    if (vis.x == kInvalidInstance)
    {
        return false;
    }
    Surface seen = visBufferSurface(whole, vis, pixel);
    float distance = length(s.position);
    float tolerance = kSeenPixels * pixelSizeAt(whole, place, s.position) + kSeenShare * distance;
    float3 apart = seen.position - s.position;
    float slant = max(abs(dot(s.geometricNormal, s.position)) / max(distance, 1e-6), 0.05);
    if (dot(seen.geometricNormal, s.geometricNormal) <= 0.5 || abs(dot(apart, s.geometricNormal)) >= tolerance ||
        length(apart) >= tolerance / slant)
    {
        return false;
    }
    float3 toCamera = directionToViewer(whole, s.position);
    if (dot(toCamera, v) >= kSeenAligned)
    {
        return true;
    }
    MaterialRecord m = whole.materials[s.material];
    float3 baseColor = m.baseColorFactor.rgb;
    if (m.baseColorTexture != 0)
    {
        baseColor *= sampleTexture(m.baseColorTexture, m.sampler, s, 0.0).rgb;
    }
    baseColor = max(rec709ToRec2020(baseColor), float3(0.0));
    float metallic = m.metallic;
    if (m.metalRoughTexture != 0)
    {
        metallic *= sampleTexture(m.metalRoughTexture, m.sampler, s, 0.0).b;
    }
    float3 diffuse = baseColor * (1.0 - metallic);
    float3 f0 = lerp(float3(0.04 * m.specular), baseColor, metallic);
    float nv = max(dot(s.normal, toCamera), kBsdfMinCos);
    float3 specular = f0 + (1.0 - f0) * pow(1.0 - nv, 5.0);
    return luminance(specular) <= kSeenMirror * luminance(specular + diffuse);
}

// The refraction at `pixel`, and the kernel that finishes it.
Tier refraction(FrameConstants* frame, uint2 pixel)
{
    uint2 vis = gStorageTexturesUint[gParams.visibility][pixel].xy;
    Surface first = visBufferSurface(frame, vis, pixel);
    Glass glass;
    if (kindOf(frame, first, glass) != Kind.Glass || (frame.flags & kFrameIndirectLighting) == 0 ||
        any(frame.materials[first.material].emissive > 0.0))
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
    // The lamps that it mirrors, or for curved glass its widened primary and interior highlights (per traced
    // pixel, so glassReflectionMain's sparse blocks do not blink highlights by block^2).
    float highlightAlpha = min(sqrt(first.normalTurn / kPi), kMaxHighlightAlpha);
    bool highlights = nv > kBsdfMinCos && highlightAlpha >= kHighlightAlpha && directLightingOn(frame);
    Random random = Random(pixel, frame.frameIndex, kRandomTranslucentResolve);
    float glintSum = 0.0;
    float3 glintPos = float3(0.0);
    float3 glintGeo = float3(0.0);
    float3 glintNorm = float3(0.0);
    float3 glintV = float3(0.0);
    float glintScale = 0.0;
    float glintIor = 1.5;
    float3 glintThroughput = float3(0.0);
    float glintReflectance = 1.0;
    float3 away = reflect(-v, glass.normal);
    bool mirrorsLamps = nv > kBsdfMinCos && highlightAlpha < kHighlightAlpha &&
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
        if (lamps)
        {
            Surface s = {};
            bool opaque = false;
            if (found)
            {
                InstanceRecord rec = frame.instances[hit.instance];
                MaterialRecord m = frame.materials[rec.material];
                if ((rec.flags & kInstanceLightProxy) == 0 && any(m.emissive > 0.0) &&
                    (m.flags & kMaterialAlphaModeMask) != kAlphaModeBlend)
                {
                    s = surfaceAt(frame, hit, path.direction);
                    opaque = (m.flags & kMaterialExtension) == 0;
                }
            }
            mirrored = reflected * quickEmission(frame, path.origin, path.direction, found, hit.distance, opaque, s);
            sum += mirrored;
            path.direction = -v;
            cross(first, glass, path, 1.0);
            continue;
        }
        Surface s = {};
        Kind kind = Kind.Opaque;
        Glass next = {};
        if (found)
        {
            s = surfaceAt(frame, hit, path.direction);
            kind = kindOf(frame, s, next);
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
            (found ? quickSeenInFrame(image, s, -path.direction, place) : skyInFrame(image, path.direction, place)))
        {
            through = path.throughput;
            break;
        }
        place = float2(-1.0);
        sum += path.throughput *
               quickEmission(frame, path.origin, path.direction, found, hit.distance, kind == Kind.Opaque, s);
        if (!found)
        {
            shown = path.throughput *
                    shineTint(float4(environmentRadiance(frame, path.direction) * frame.exposure, 0.0));
            break;
        }
        if (kind == Kind.Glass)
        {
            if (highlights)
            {
                float3 iv = -path.direction;
                float3 inorm = dot(next.normal, iv) > kBsdfMinCos ? next.normal : s.geometricNormal;
                bool inside = next.filled && !s.frontFace;
                float eta = inside ? 1.0 / next.ior : next.ior;
                float f = fresnelDielectric(saturate(dot(inorm, iv)), eta);
                if (f < 0.99999 && f > 0.0)
                {
                    float3 refl = path.throughput * (next.transmission * f);
                    float w = luminance(refl);
                    glintSum += w;
                    if (random.next() * glintSum < w)
                    {
                        glintPos = s.position;
                        glintGeo = s.geometricNormal;
                        glintNorm = inorm;
                        glintV = iv;
                        glintScale = s.vertexScale;
                        glintIor = next.ior;
                        glintThroughput = refl;
                        glintReflectance = max(next.transmission * f, 1e-4);
                    }
                }
            }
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
    if (highlights)
    {
        // Stochastically pick one interface (primary or interior glint) by Fresnel weight so each curved glass
        // pixel runs one highlight risDirect instead of two.
        float wPrimary = max(reflected, 1e-4);
        float wTotal = wPrimary + glintSum;
        bool primary = glintSum <= 0.0 || random.next() * wTotal < wPrimary;
        PathVertex h = {};
        h.position = primary ? first.position : glintPos;
        h.geometric = primary ? first.geometricNormal : glintGeo;
        h.v = primary ? v : glintV;
        h.vertexScale = primary ? first.vertexScale : glintScale;
        h.material.normal = primary ? glass.normal : glintNorm;
        setHighlight(frame, h, primary ? glass.ior : glintIor, highlightAlpha);
        float3 weight = primary ? float3(wTotal / wPrimary)
                                : glintThroughput * (wTotal / max(luminance(glintThroughput), 1e-12)) / glintReflectance;
        sum += weight * risDirect(frame, gParams.tiles, h, true, random);
    }
    bool shows = any(through > 0.0);
    // A negative guide roughness marks smooth curved glass for motion reconstruction. A pane has zero turn.
    gStorageTextures[gParams.guide][pixel] = float4(glass.normal, first.normalTurn > 1e-9 ? -1.0 : 0.0);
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
