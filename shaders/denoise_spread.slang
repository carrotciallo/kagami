// SPDX-License-Identifier: Apache-2.0
// dn_spread (docs/rendering.md §6.4): beside a lighting grid, spreads the rare samples that outshine their
// surroundings by far over the surface around them. One such sample stands for a lamp or a bright wall that few rays
// find. dn_atrous takes it for an edge of the light and keeps it, and with a sample for every block of pixels it
// stayed as a blot for the length of the history. No light is lost, as it would be by clamping.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<DenoiseSpreadParams> gParams;

// A thread takes 2x2 pixels, so that the tiles are wide enough for the light of one sample to vanish in them.
static const uint kGroup = 16;
static const uint kTile = 2 * kGroup;
static const uint kPixels = kTile * kTile;
// Pixels of a tile share light with those of one key: the instance and the axis that the surface faces.
// From kMetalKeys on they are metals, all of whose light is a reflection: there a key is one cell of their normals in one
// patch of the tile. Across a whole tile the light filled in what a metal reflects dark.
static const uint kKeys = 96;
static const uint kMetalKeys = 32;
static const float kMetalCell = 0.35; // Width.
static const uint kMetalPatch = 8;    // Pixels.
// From here on its indirect light changes little across a tile, and has only the few GI rays (specTraceLimit).
static const float kMetalWideRoughness = 0.6;
static const uint kNoKey = 0xFFFFFFFFu;
static const uint kSignals = 3; // Diffuse, direct, specular.
static const uint kDirectSignal = 1;
static const uint kSpecularSignal = 2;
static const float kSpreadMaxMetallic = 0.5;
// Smoother surfaces keep their reflections, which have a shape and come from rays of their own (spec_trace).
static const float kSpreadMinRoughness = 0.3;
// What a sample keeps, in means of the samples of its key, whose own brightest count for as much at most. Direct
// light has more shape of its own.
static const float kKept[kSignals] = { 8.0, 16.0, 6.0 };

// Luminance, in f16 its low half; and that which the history of the pixel holds: a shadow among the pixels is to stay
// one. kNotShared for a signal that the pixel keeps to itself.
groupshared uint gLight[kSignals][kPixels];
static const uint kNotShared = 0xFFFFFFFFu;
groupshared uint gKey[kPixels]; // Of diffuse and direct light; from bit 8 on, of specular light.
// Sums per signal and key, in fixed point: a tile has 2^10 terms, none above kFixedOne.
static const uint kSums = kSignals * kKeys;
static const float kFixedOne = 1048576.0;
static const float kExcessRange = 32.0; // A channel is at most 17 times the luminance.
groupshared uint gBrightest[kSignals]; // The bits of its luminance, which order as the floats do.
groupshared uint gCount[kSums];
groupshared uint gTotal[kSums];
groupshared uint gCapped[kSums];
groupshared uint gWindows[kSums];
groupshared uint gExcess[kSums][3];

// The key's sums for `signal`.
uint sumOf(uint signal, uint i)
{
    return signal * kKeys + (signal == kSpecularSignal ? gKey[i] >> 8 : gKey[i] & 255u);
}

float lightOf(uint signal, uint i)
{
    return unpackHalfPair(gLight[signal][i]).x;
}

float heldOf(uint signal, uint i)
{
    return unpackHalfPair(gLight[signal][i]).y;
}

bool shares(uint signal, uint i)
{
    return gKey[i] != kNoKey && gLight[signal][i] != kNotShared;
}

// Fixed-point units per luminance.
float unitsOf(uint signal)
{
    return kFixedOne / max(asfloat(gBrightest[signal]), 1e-12);
}

// The luminance that a sample keeps at most, from the light of its key's pixels.
float keptLight(uint sum, uint total)
{
    uint signal = sum / kKeys;
    return kKept[signal] * float(total) / (unitsOf(signal) * float(max(gCount[sum], 1)));
}

uint surfaceKey(uint instance, float3 n)
{
    float3 a = abs(n);
    uint axis = a.x > a.y && a.x > a.z ? 0 : a.y > a.z ? 1 : 2;
    uint face = 2 * axis + (n[axis] < 0.0 ? 1 : 0);
    return ((instance * 6 + face) * 0x9E3779B1u) >> 27;
}

// The cells lie elsewhere in every frame, as the tiles do.
uint metalKey(uint instance, float3 n, uint2 at, uint frameIndex)
{
    uint seed = pcgHash(frameIndex);
    float3 shift = float3(uint3(seed, seed >> 10, seed >> 20) & 1023u) / 1024.0;
    uint3 cell = uint3((n + 1.0) / kMetalCell + shift);
    uint2 patch = at / kMetalPatch;
    return kMetalKeys + 4 * (patch.y * (kTile / kMetalPatch) + patch.x) +
           (pcgHash(cell.x ^ pcgHash(cell.y ^ pcgHash(cell.z ^ pcgHash(instance ^ seed)))) >> 30);
}

// The share of the light that a pixel of the tile takes falls to 0 at the border, which would show otherwise.
float window(uint2 at)
{
    float2 t = sin((float2(at) + 0.5) * (kPi / float(kTile)));
    return t.x * t.x * t.y * t.y;
}

// What a pixel whose history holds `held` takes beside others, where samples keep `limit` (kKept means). Those that hold
// the mean or more take the same: in full proportion the brighter ones grew at the cost of the others. Never nothing,
// for light that is new. In the small patches of a metal the square made clouds out of noise.
float sharing(uint sum, float held, float limit)
{
    float share = saturate(held * kKept[sum / kKeys] / max(limit, 1e-12));
    return max(sum % kKeys >= kMetalKeys ? share : share * share, 0.01);
}

[shader("compute")]
[numthreads(16, 16, 1)]
void dnSpreadMain(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    DenoiseSpreadParams p = gParams;
    FrameConstants* frame = p.frame;
    // The tiles lie elsewhere in every frame, by the R2 sequence (Roberts 2018), so that the history shows none.
    float2 shift = frac(float2(uint2(3242174889u, 2447445414u) * frame.frameIndex) * (1.0 / 4294967296.0));
    int2 origin = int2(group.xy * kTile) - int2(shift * float(kTile));
    uint slots[kSignals] = { p.diffuse, p.direct, p.specular };
    uint histories[kSignals] = { p.slowDiffuse, p.slowDirect, p.slowSpecular };
    for (uint sum = index; sum < kSums; sum += kGroup * kGroup)
    {
        gCount[sum] = 0;
        gTotal[sum] = 0;
        gCapped[sum] = 0;
        gWindows[sum] = 0;
        gExcess[sum] = { 0, 0, 0 };
    }
    if (index < kSignals)
    {
        gBrightest[index] = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    float4 values[kSignals][4];
    for (uint k = 0; k < 4; ++k)
    {
        uint2 at = 2 * local.xy + uint2(k & 1, k >> 1);
        int2 pixel = origin + int2(at);
        uint key = kNoKey;
        bool rough = false;
        bool metal = false;
        for (uint s = 0; s < kSignals; ++s)
        {
            values[s][k] = float4(0.0);
        }
        if (all(pixel >= 0) && all(pixel < int2(frame.extent)))
        {
            uint instance = gStorageTexturesUint[p.visibility][uint2(pixel)].x;
            bool finite = true;
            for (uint s = 0; s < kSignals; ++s)
            {
                values[s][k] = gStorageTextures[slots[s]][uint2(pixel)];
                finite = finite && all(isfinite(values[s][k]));
            }
            // dn_temporal starts the history of pixels that are not finite over.
            if (instance != kInvalidInstance && finite)
            {
                float4 normal = gStorageTextures[p.normals][uint2(pixel)];
                rough = normal.w >= kSpreadMinRoughness;
                metal = gStorageTextures[p.geometric][uint2(pixel)].w > kSpreadMaxMetallic;
                uint surface = surfaceKey(instance, normal.xyz);
                key = metal ? metalKey(instance, normal.xyz, at, frame.frameIndex) : surface;
                key |= (normal.w < kMetalWideRoughness ? key : surface) << 8;
            }
        }
        uint i = at.y * kTile + at.x;
        uint2 q = uint2(0);
        bool known = key != kNoKey && p.slowDiffuse != kNoSignal;
        if (known)
        {
            float2 before = previousUnjitteredPixel(frame, uint2(pixel), gStorageTextures[p.motion][uint2(pixel)].xy);
            q = uint2(clamp(int2(floor(before)), int2(0), int2(frame.prevInternalExtent) - 1));
        }
        gKey[i] = key;
        for (uint s = 0; s < kSignals; ++s)
        {
            float held = known ? luminance(gStorageTextures[histories[s]][q].rgb) * frame.exposureRatio : 1.0;
            bool kept = s == kSpecularSignal && !rough;
            float2 light = min(float2(luminance(values[s][k].rgb), held), 65504.0);
            gLight[s][i] = kept ? kNotShared : packHalfPair(light);
            if (shares(s, i))
            {
                InterlockedMax(gBrightest[s], asuint(lightOf(s, i)));
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    uint4 pixels = (2 * local.y + uint4(0, 0, 1, 1)) * kTile + 2 * local.x + uint4(0, 1, 0, 1);
    for (uint k = 0; k < 4 * kSignals; ++k)
    {
        uint s = k >> 2;
        uint i = pixels[k & 3];
        if (shares(s, i))
        {
            uint sum = sumOf(s, i);
            InterlockedAdd(gCount[sum], 1);
            InterlockedAdd(gTotal[sum], uint(lightOf(s, i) * unitsOf(s) + 0.5));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint k = 0; k < 4 * kSignals; ++k)
    {
        uint s = k >> 2;
        uint i = pixels[k & 3];
        if (shares(s, i))
        {
            uint sum = sumOf(s, i);
            InterlockedAdd(gCapped[sum], uint(min(lightOf(s, i), keptLight(sum, gTotal[sum])) * unitsOf(s) + 0.5));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint k = 0; k < 4 * kSignals; ++k)
    {
        uint s = k >> 2;
        uint i = pixels[k & 3];
        if (!shares(s, i))
        {
            continue;
        }
        uint sum = sumOf(s, i);
        float limit = keptLight(sum, gCapped[sum]);
        float light = lightOf(s, i);
        float share = window(uint2(i % kTile, i / kTile)) * sharing(sum, heldOf(s, i), limit);
        InterlockedAdd(gWindows[sum], uint(share * kFixedOne + 0.5));
        if (light > limit)
        {
            uint3 excess = uint3(values[s][k & 3].rgb * ((1.0 - limit / light) * unitsOf(s) / kExcessRange) + 0.5);
            InterlockedAdd(gExcess[sum][0], excess.x);
            InterlockedAdd(gExcess[sum][1], excess.y);
            InterlockedAdd(gExcess[sum][2], excess.z);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint k = 0; k < 4; ++k)
    {
        uint2 at = 2 * local.xy + uint2(k & 1, k >> 1);
        uint pixelIndex = at.y * kTile + at.x;
        uint key = gKey[pixelIndex];
        for (uint s = 0; s < kSignals && key != kNoKey; ++s)
        {
            if (gLight[s][pixelIndex] == kNotShared)
            {
                continue;
            }
            uint sum = sumOf(s, pixelIndex);
            float3 spread = float3(gExcess[sum][0], gExcess[sum][1], gExcess[sum][2]) * (kExcessRange / unitsOf(s));
            if (any(spread > 0.0))
            {
                float limit = keptLight(sum, gCapped[sum]);
                float share = window(at) * sharing(sum, heldOf(s, pixelIndex), limit) * kFixedOne / float(max(gWindows[sum], 1));
                float4 v = values[s][k];
                float l = luminance(v.rgb);
                float kept = l > limit ? limit / l : 1.0;
                gStorageTextures[slots[s]][uint2(origin + int2(at))] =
                    float4(min(v.rgb * kept + spread * share, float3(kMaxSignal)), v.w);
                if (s == kDirectSignal && kept < 1.0)
                {
                    gStorageTextures[p.direction][uint2(origin + int2(at))] *= kept;
                }
            }
        }
    }
}
