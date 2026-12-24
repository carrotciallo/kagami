// SPDX-License-Identifier: Apache-2.0
// Thin-lens depth of field (docs/rendering.md §11). The circle of confusion of a point at view
// depth z with the focus plane at depth zf along its ray has radius, in native pixels,
//   coc = cocScale * (1 - zf / z) / (zf - focalLength),
// positive behind the focus plane (far) and negative in front (near); tilt-shift tilts the plane.
//   dofPrepareMain:   per half-resolution texel: the CoC of its 2x2 native pixels, the far field
//                     eroded by one pixel, written at native resolution; the CoC of the pixel with
//                     the largest |CoC|, in half pixels, and the mean radiance of the pixels within
//                     1 px of that CoC.
//   dofTilesMain:     per 8x8 half-resolution tile, the largest |CoC|.
//   dofGatherMain:    48 samples on a golden-angle spiral with the radius of the largest |CoC|
//                     over the 3x3 tiles around this texel's (at most kMaxRadius).
//                     Far field: samples at or behind the focus plane, weighted by whether their
//                     CoC, capped at the center's (a background never blurs over what is in front
//                     of it), reaches the center. Near field: samples in front scatter their color
//                     over their own CoC disk, so their weight is the disk's share of a sample's
//                     area; the sum is the near coverage.
//   dofCompositeMain: native: blends the sharp radiance toward the far field (bilateral upsample
//                     on the CoC) over a CoC radius of 1 to 2 native pixels, then the near field
//                     over it by its coverage. A plane in focus keeps its pixels exactly.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/passes.slang";
import "common/post.slang";

[[vk::push_constant]] ConstantBuffer<DofParams> gParams;

static const float kMaxRadius = 16.0; // Half pixels.
static const int kSamples = 48;
static const float kGoldenAngle = 2.39996323;
static const uint kTile = 8; // Half pixels.
static const float kFarFocus = 1.0e6; // Meters: a focus plane parallel to the ray.

// Signed CoC radius, native pixels, of the internal pixel under native pixel `p`.
float cocAt(uint2 p)
{
    uint2 internal = min(uint2((float2(p) + 0.5) * float2(gParams.extent) / float2(gParams.nativeExtent)),
                         gParams.extent - 1);
    float4 position = gStorageTextures[gParams.position][internal];
    bool sky = position.w <= 0.0;
    float3 dir = sky ? gParams.forward : position.xyz / position.w;
    float dn = dot(dir, gParams.focusNormal);
    float t = dn > 1.0e-4 ? gParams.focusDistance * dot(gParams.forward, gParams.focusNormal) / dn : kFarFocus;
    float zf = min(t * dot(dir, gParams.forward), kFarFocus);
    float ratio = sky ? 0.0 : zf / dot(position.xyz, gParams.forward);
    // Tilt can put an off-axis intersection at or inside the focal length. Keep the
    // denominator positive without moving the tilted plane or inverting near and far.
    float focusGap = max(zf - gParams.focalLength, max(gParams.focalLength * 1.0e-4, 1.0e-6));
    return gParams.cocScale * (1.0 - ratio) / focusGap;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void dofPrepareMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gParams.halfExtent))
    {
        return;
    }
    // The raw CoC of the 4x4 native pixels around this texel's 2x2.
    int2 origin = int2(id.xy * 2) - 1;
    float raw[4][4];
    for (int y = 0; y < 4; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            raw[y][x] = cocAt(uint2(clamp(origin + int2(x, y), int2(0), int2(gParams.nativeExtent) - 1)));
        }
    }
    // The far field eroded by one pixel: a pixel next to one nearer the focus takes that CoC. The
    // radiance and the position of an edge pixel may come from different sides of the edge
    // (jittered samples against the position's pixel center, or an antialiased TAAU edge), and an
    // in-focus color with the background's CoC would spread a halo around the sharp object.
    float cocs[4];
    float coc = 0.0;
    for (uint i = 0; i < 4; ++i)
    {
        int x = 1 + int(i & 1);
        int y = 1 + int(i >> 1);
        float c = raw[y][x];
        if (c > 0.0)
        {
            c = min(c, max(min(min(raw[y][x - 1], raw[y][x + 1]), min(raw[y - 1][x], raw[y + 1][x])), 0.0));
        }
        cocs[i] = c;
        coc = abs(c) > abs(coc) ? c : coc;
        uint2 p = id.xy * 2 + uint2(i & 1, i >> 1);
        if (all(p < gParams.nativeExtent))
        {
            gStorageTextures[gParams.coc][p] = float4(c, 0.0, 0.0, 0.0);
        }
    }
    // Only the pixels of the chosen layer: an edge texel would otherwise spread the color of a
    // sharp neighbor with the blurred one's CoC.
    float3 sum = float3(0.0);
    float count = 0.0;
    for (uint i = 0; i < 4; ++i)
    {
        if (abs(cocs[i] - coc) <= 1.0)
        {
            sum += gStorageTextures[gParams.radiance][min(id.xy * 2 + uint2(i & 1, i >> 1), gParams.nativeExtent - 1)].rgb;
            count += 1.0;
        }
    }
    gStorageTextures[gParams.halved][id.xy] = float4(sum / count, 0.5 * coc);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void dofTilesMain(uint3 id : SV_DispatchThreadID)
{
    uint2 tiles = (gParams.halfExtent + kTile - 1) / kTile;
    if (any(id.xy >= tiles))
    {
        return;
    }
    float largest = 0.0;
    for (uint y = 0; y < kTile; ++y)
    {
        for (uint x = 0; x < kTile; ++x)
        {
            largest = max(largest, abs(loadClamped(gParams.halved, int2(id.xy * kTile + uint2(x, y)), gParams.halfExtent).a));
        }
    }
    gStorageTextures[gParams.tiles][id.xy] = float4(largest, 0.0, 0.0, 0.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void dofGatherMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gParams.halfExtent))
    {
        return;
    }
    float4 center = gStorageTextures[gParams.halved][id.xy];
    uint2 tiles = (gParams.halfExtent + kTile - 1) / kTile;
    float largest = 0.0;
    for (uint i = 0; i < 9; ++i)
    {
        int2 tile = int2(id.xy / kTile) + int2(int(i % 3) - 1, int(i / 3) - 1);
        largest = max(largest, loadClamped(gParams.tiles, tile, tiles).x);
    }
    float radius = min(largest, kMaxRadius);
    if (radius < 0.5)
    {
        gStorageTextures[gParams.far][id.xy] = float4(center.rgb, 1.0);
        gStorageTextures[gParams.near][id.xy] = float4(0.0);
        return;
    }
    float farCap = max(center.a, 0.0);
    float3 farSum = center.rgb;
    float farWeight = 1.0;
    float3 nearSum = float3(0.0);
    float nearWeight = 0.0;
    float sampleArea = radius * radius / float(kSamples); // Over pi, like the CoC disks below.
    for (int i = 0; i < kSamples; ++i)
    {
        float r = radius * sqrt((float(i) + 0.5) / float(kSamples));
        float angle = float(i) * kGoldenAngle;
        int2 texel = int2(floor(float2(id.xy) + 0.5 + r * float2(cos(angle), sin(angle))));
        if (all(texel == int2(id.xy)))
        {
            continue; // The center counts once, above.
        }
        // Distance between texel centers: a texel in focus (CoC 0) never reaches a neighbor.
        float d = length(float2(texel - int2(id.xy)));
        float4 s = loadClamped(gParams.halved, texel, gParams.halfExtent);
        if (s.a >= 0.0)
        {
            float w = saturate(min(s.a, farCap) - d + 1.0);
            farSum += w * s.rgb;
            farWeight += w;
        }
        else if (s.a <= -1.0)
        {
            float w = saturate(-s.a - d + 1.0) * sampleArea / (s.a * s.a);
            nearSum += w * s.rgb;
            nearWeight += w;
        }
    }
    gStorageTextures[gParams.far][id.xy] = float4(farSum / farWeight, 1.0);
    // Premultiplied, so the composite's bilinear fetch blends coverage and color together.
    float coverage = saturate(nearWeight);
    gStorageTextures[gParams.near][id.xy] =
        float4(nearWeight > 0.0 ? nearSum * (coverage / nearWeight) : float3(0.0), coverage);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void dofCompositeMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gParams.nativeExtent))
    {
        return;
    }
    float4 sharp = gStorageTextures[gParams.radiance][id.xy];
    float2 q = (float2(id.xy) + 0.5) * 0.5;
    float4 near = bilinearClamped(gParams.near, q, gParams.halfExtent);
    float coc = gStorageTextures[gParams.coc][id.xy].x;
    // Far field: bilinear taps whose half-resolution CoC matches this pixel's, so a blurred pixel
    // next to a sharp edge does not take the sharp texel's far value.
    float2 t = q - 0.5;
    int2 base = int2(floor(t));
    float2 f = t - float2(base);
    float3 far = float3(0.0);
    float weight = 0.0;
    for (uint i = 0; i < 4; ++i)
    {
        int2 o = int2(i & 1, i >> 1);
        float bilinear = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);
        float tapCoc = 2.0 * loadClamped(gParams.halved, base + o, gParams.halfExtent).a;
        float w = bilinear * (abs(tapCoc - coc) <= max(1.0, 0.5 * abs(coc)) ? 1.0 : 1.0e-4);
        far += w * loadClamped(gParams.far, base + o, gParams.halfExtent).rgb;
        weight += w;
    }
    far /= max(weight, 1.0e-8);
    float3 color = lerp(sharp.rgb, far, saturate(coc - 1.0));
    gStorageTextures[gParams.radiance][id.xy] = float4(color * (1.0 - near.a) + near.rgb, sharp.a);
}
