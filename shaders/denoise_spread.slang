// SPDX-License-Identifier: Apache-2.0
// dn_spread (docs/rendering.md §6.2): beside a lighting grid, spreads the rare samples that outshine their
// surroundings by far over the surface around them. One such sample stands for a lamp or a bright wall that few rays
// find. dn_atrous takes it for an edge of the light and keeps it, and with a sample for every block of pixels it
// stayed as a blot for the length of the history. No light is lost, as it would be by clamping.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/sampling.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<DenoiseSpreadParams> gParams;

// A thread takes 2x2 pixels, so that the tiles are wide enough for the light of one sample to vanish in them.
static const uint kGroup = 16;
static const uint kTile = 2 * kGroup;
static const uint kPixels = kTile * kTile;
// Pixels of a tile share light with those of one key: the instance and the axis that the surface faces.
static const uint kKeys = 32;
static const uint kNoKey = kKeys;
static const uint kSignals = 2; // Diffuse, direct.
// What a sample keeps, in means of the samples of its key, whose own brightest count for as much at most. Direct
// light has more shape of its own.
static const float kKept[kSignals] = { 8.0, 16.0 };

groupshared float gLight[kSignals][kPixels]; // Luminance.
// The luminance that the history of a pixel holds: a shadow among the pixels is to stay one.
groupshared float gHeld[kSignals][kPixels];
groupshared uint gKey[kPixels];
// Every thread sums one of kParts parts of the tile for one signal and key.
static const uint kParts = 4;
static const uint kSums = kSignals * kKeys;
groupshared float2 gCounts[kSums * kParts]; // Pixels and their light.
groupshared float gCapped[kSums * kParts];
groupshared float4 gExcess[kSums * kParts]; // And the shares of the pixels.

// The luminance that a sample keeps at most, from the light of its key's pixels.
float keptLight(uint sum, float light)
{
    float count = 0.0;
    for (uint i = 0; i < kParts; ++i)
    {
        count += gCounts[sum + i * kSums].x;
    }
    return kKept[sum / kKeys] * light / max(count, 1.0);
}

float limitOf(uint sum)
{
    float capped = 0.0;
    for (uint i = 0; i < kParts; ++i)
    {
        capped += gCapped[sum + i * kSums];
    }
    return keptLight(sum, capped);
}

uint surfaceKey(uint instance, float3 n)
{
    float3 a = abs(n);
    uint axis = a.x > a.y && a.x > a.z ? 0 : a.y > a.z ? 1 : 2;
    uint face = 2 * axis + (n[axis] < 0.0 ? 1 : 0);
    return ((instance * 6 + face) * 0x9E3779B1u) >> 27;
}

// The share of the light that a pixel of the tile takes falls to 0 at the border, which would show otherwise.

float window(uint2 at)
{
    float2 t = sin((float2(at) + 0.5) * (kPi / float(kTile)));
    return t.x * t.x * t.y * t.y;
}

// What a pixel whose history holds `held` takes beside others, where samples keep `limit` (kKept means). Those that hold
// the mean or more take the same: in full proportion the brighter ones grew at the cost of the others. Never nothing,
// for light that is new.
float sharing(uint signal, float held, float limit)
{
    float share = saturate(held * kKept[signal] / max(limit, 1e-12));
    return max(share * share, 0.01);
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
    uint slots[kSignals] = { p.diffuse, p.direct };
    float4 values[kSignals][4];
    for (uint k = 0; k < 4; ++k)
    {
        uint2 at = 2 * local.xy + uint2(k & 1, k >> 1);
        int2 pixel = origin + int2(at);
        uint key = kNoKey;
        values[0][k] = float4(0.0);
        values[1][k] = float4(0.0);
        if (all(pixel >= 0) && all(pixel < int2(frame.extent)))
        {
            uint instance = gStorageTexturesUint[p.visibility][uint2(pixel)].x;
            values[0][k] = gStorageTextures[slots[0]][uint2(pixel)];
            values[1][k] = gStorageTextures[slots[1]][uint2(pixel)];
            // dn_temporal starts the history of pixels that are not finite over.
            if (instance != kInvalidInstance && all(isfinite(values[0][k])) && all(isfinite(values[1][k])))
            {
                key = surfaceKey(instance, gStorageTextures[p.normals][uint2(pixel)].xyz);
            }
        }
        uint i = at.y * kTile + at.x;
        gHeld[0][i] = 1.0;
        gHeld[1][i] = 1.0;
        if (key != kNoKey && p.slowDiffuse != kNoSignal)
        {
            float2 before = previousUnjitteredPixel(frame, uint2(pixel), gStorageTextures[p.motion][uint2(pixel)].xy);
            uint2 q = uint2(clamp(int2(floor(before)), int2(0), int2(frame.prevInternalExtent) - 1));
            gHeld[0][i] = luminance(gStorageTextures[p.slowDiffuse][q].rgb) * frame.exposureRatio;
            gHeld[1][i] = luminance(gStorageTextures[p.slowDirect][q].rgb) * frame.exposureRatio;
        }
        gKey[i] = key;
        gLight[0][i] = luminance(values[0][k].rgb);
        gLight[1][i] = luminance(values[1][k].rgb);
    }
    GroupMemoryBarrierWithGroupSync();
    uint sum = index % kSums;
    uint own = sum % kKeys;
    uint signal = sum / kKeys;
    uint first = index / kSums;
    float2 counts = float2(0.0);
    for (uint i = first; i < kPixels; i += kParts)
    {
        counts += gKey[i] == own ? float2(1.0, gLight[signal][i]) : float2(0.0);
    }
    gCounts[index] = counts;
    GroupMemoryBarrierWithGroupSync();
    float light = 0.0;
    for (uint k = 0; k < kParts; ++k)
    {
        light += gCounts[sum + k * kSums].y;
    }
    float limit = keptLight(sum, light);
    float capped = 0.0;
    for (uint i = first; i < kPixels && counts.x > 0.0; i += kParts)
    {
        capped += gKey[i] == own ? min(gLight[signal][i], limit) : 0.0;
    }
    gCapped[index] = capped;
    GroupMemoryBarrierWithGroupSync();
    limit = limitOf(sum);
    float3 excess = float3(0.0);
    float windows = 0.0;
    for (uint i = first; i < kPixels && counts.x > 0.0; i += kParts)
    {
        if (gKey[i] != own)
        {
            continue;
        }
        float2 at = float2(i % kTile, i / kTile);
        windows += window(uint2(at)) * sharing(signal, gHeld[signal][i], limit);
        if (gLight[signal][i] > limit)
        {
            int2 pixel = origin + int2(at);
            excess += gStorageTextures[slots[signal]][uint2(pixel)].rgb * (1.0 - limit / gLight[signal][i]);
        }
    }
    gExcess[index] = float4(excess, windows);
    GroupMemoryBarrierWithGroupSync();
    for (uint k = 0; k < 4; ++k)
    {
        uint2 at = 2 * local.xy + uint2(k & 1, k >> 1);
        uint key = gKey[at.y * kTile + at.x];
        for (uint s = 0; s < kSignals && key != kNoKey; ++s)
        {
            float4 spread = float4(0.0);
            for (uint i = 0; i < kParts; ++i)
            {
                spread += gExcess[s * kKeys + key + i * kSums];
            }
            if (any(spread.rgb > 0.0))
            {
                float limit = limitOf(s * kKeys + key);
                float share = window(at) * sharing(s, gHeld[s][at.y * kTile + at.x], limit) / max(spread.w, 1e-12);
                float4 v = values[s][k];
                float l = luminance(v.rgb);
                float kept = l > limit ? limit / l : 1.0;
                gStorageTextures[slots[s]][uint2(origin + int2(at))] =
                    float4(min(v.rgb * kept + spread.rgb * share, float3(kMaxSignal)), v.w);
                if (s == 1 && kept < 1.0)
                {
                    gStorageTextures[p.direction][uint2(origin + int2(at))] *= kept;
                }
            }
        }
    }
}
