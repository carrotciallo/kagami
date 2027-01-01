// SPDX-License-Identifier: Apache-2.0
// dn_dynamic (docs/rendering.md §6.2): where this frame's light changes, before dn_temporal joins it to its histories.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/random.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<DenoiseDynamicParams> gDynamic;

// Marks in the 3x3 pixels that make direct light dynamic. Where a dim emitter moves, few of the samples pick
// it: with one mark enough, the glowing rim of a turning mirror kept the light of a still lamp grainy.
static const uint kDirectMarks = 3;
// The marks of kSignalBrightened that do so, of the pixels drawn from a disk around it.
static const uint kBrightenedMarks = 2;
static const uint kBrightenedTaps = 24;
static const float kBrightenedRadius = 10.0; // Pixels.
// Where a lamp goes on or off, the histories that are far off start over. Among thousands of lamps one sample tells
// nothing, so each 8x8 pixels compare the mean of kSwitchTaps samples per pixel, from the 40x40 around them, with the
// histories there: a ratio of kSwitchRatio counts, and so does a share of kSwitchShare that is kSwitchSigmas times
// its standard error. A change below kSwitchSeen of all the light there is not worth the grain of new histories.
static const uint kSwitchTaps = 8;
static const float kSwitchReach = 20.0; // Pixels.
static const float kSwitchRatio = 2.0;
static const float kSwitchShare = 0.1;
static const float kSwitchSigmas = 4.0;
static const float kSwitchSeen = 0.125;
static const float kSwitchRestart = 0.25;

// This frame's direct and diffuse samples, and the histories of their pixels, summed over some of the pixels around.
struct SwitchSums
{
    float2 light;
    float2 held;
    float2 squares; // Of the differences between the two.
    float count;
};

groupshared SwitchSums gSwitch[64];

SwitchSums switchSums(DenoiseDynamicParams p, uint2 pixel, uint2 group)
{
    SwitchSums sums = {};
    FrameConstants* frame = p.frame;
    Random random = Random(pixel, frame.frameIndex, kRandomDenoise);
    for (uint i = 0; i < kSwitchTaps; ++i)
    {
        int2 q = int2(float2(group * 8 + 4) + (random.next2() * 2.0 - 1.0) * kSwitchReach);
        if (any(q < 0) || any(q >= int2(frame.extent)))
        {
            continue;
        }
        int2 before = int2(floor(previousUnjitteredPixel(frame, uint2(q), gStorageTextures[p.motion][uint2(q)].xy)));
        if (any(before < 0) || any(before >= int2(frame.prevInternalExtent)))
        {
            continue;
        }
        float2 light = float2(luminance(gStorageTextures[p.direct][uint2(q)].rgb),
                              luminance(gStorageTextures[p.diffuse][uint2(q)].rgb));
        float2 held = frame.exposureRatio *
                      float2(luminance(gStorageTextures[p.directHistory][uint2(before)].rgb),
                             luminance(gStorageTextures[p.diffuseHistory][uint2(before)].rgb));
        if (all(isfinite(light)))
        {
            sums.light += light;
            sums.held += held;
            sums.squares += (light - held) * (light - held);
            sums.count += 1.0;
        }
    }
    return sums;
}

// The least ages of the direct (x) and the diffuse light (y) of the group. Light that is gone goes at once; light that
// has come fades in over some frames, without the grain of new histories, unless it supplies over a quarter of the light.
uint2 switchedAges()
{
    SwitchSums all = {};
    for (uint i = 0; i < 64; ++i)
    {
        all.light += gSwitch[i].light;
        all.held += gSwitch[i].held;
        all.squares += gSwitch[i].squares;
        all.count += gSwitch[i].count;
    }
    float2 difference = abs(all.held - all.light);
    float2 noise = sqrt(max(all.squares - difference * difference / max(all.count, 1.0), 0.0));
    bool2 far = all.held > kSwitchRatio * all.light || all.light > kSwitchRatio * all.held ||
                (difference > kSwitchSigmas * noise && difference > kSwitchShare * all.held);
    float2 share = difference / max(all.light.x + all.light.y, 1e-9);
    bool2 restart = all.held > all.light || share > kSwitchRestart;
    uint2 ages = select(far && share > kSwitchSeen,
                        select(restart, uint2(kUncoveredAge), uint2(kDynamicFrames)), uint2(0));
    // When the lost direct light exceeds all remaining light, its reflections are stale too.
    if (far.x && all.held.x > all.light.x && share.x > 1.0)
    {
        ages.y = kUncoveredAge;
    }
    return ages;
}

// dn_dynamic (§6.2): the ages of dynamic light (common/signals.slang), kDynamicFrames where a ray of this frame
// met a moving instance or a changed emitter in the 3×3 neighborhood (GI rays find them sparsely, so one is
// enough; shadow rays need kDirectMarks), otherwise
// those of the reprojected pixel minus 1. A shadow ray and a GI ray mark their own light alone: beside
// something that moves, still shadows keep their long history. Unblocked light from a moving emitter has ages
// of its own (kSmoothFrames), under which it averages more frames.
[shader("compute")]
[numthreads(8, 8, 1)]
void dnDynamicMain(uint3 id : SV_DispatchThreadID, uint3 group : SV_GroupID, uint index : SV_GroupIndex)
{
    FrameConstants* frame = gDynamic.frame;
    DenoiseDynamicParams p = gDynamic;
    uint2 switched = uint2(0);
    if ((frame.flags & kFrameLampsSwitched) != 0 && p.reset == 0 && p.directHistory != kNoDirectHistory)
    {
        gSwitch[index] = switchSums(p, id.xy, group.xy);
        GroupMemoryBarrierWithGroupSync();
        switched = switchedAges();
    }
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    int2 extent = int2(frame.extent);
    bool indirect = false;
    uint edges = 0;
    uint smooth = 0;
    uint uncovered = 0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            int2 q = int2(id.xy) + int2(dx, dy);
            if (all(q >= 0) && all(q < extent))
            {
                uint marks = signalMarks(frame, p.marks, uint2(q));
                edges += (marks & kSignalDynamicDirect) != 0 ? 1 : 0;
                smooth += (marks & kSignalMovingEmitter) != 0 ? 1 : 0;
                uncovered += (marks & kSignalUncovered) != 0 ? 1 : 0;
                indirect = indirect || (marks & kSignalDynamicIndirect) != 0;
            }
        }
    }
    int2 previous = int2(floor(previousUnjitteredPixel(frame, id.xy, gStorageTextures[p.motion][id.xy].xy)));
    bool seen = p.reset == 0 && all(previous >= 0) && all(previous < int2(frame.prevInternalExtent));
    // Few pixels draw an emitter that lights up while it is small, and those that do not would stay dark dots
    // under their long histories: the marks of the brightened ones reach further.
    uint brightened = 0;
    for (uint i = 0; i < kBrightenedTaps && (frame.flags & kFrameLampsChanged) != 0; ++i)
    {
        float angle = 2.39996323 * float(i);
        int2 q = int2(id.xy) + int2(round(kBrightenedRadius * sqrt(float(i) / float(kBrightenedTaps)) * float2(cos(angle), sin(angle))));
        brightened += all(q >= 0) && all(q < extent) && signalMarked(frame, p.marks, uint2(q), kSignalBrightened) ? 1 : 0;
    }
    uint2 ages = uint2(0);
    if (seen)
    {
        ages = unpackAges(gStorageTextures[p.ageIn][uint2(previous)].x);
        ages.x = ages.x == kUncoveredAge || ages.x == kUncoveredAge + 1 ? 0 : max(ages.x, 1) - 1;
        ages.y = ages.y == kUncoveredAge ? 0 : max(ages.y, 1) - 1;
    }
    // What moves also shades the light of other, dimmer emitters: a few such rays do not make an edge.
    bool2 marked = bool2(edges >= kDirectMarks && 3 * edges >= smooth, indirect);
    // A restarted filter holds no light from before the motion.
    ages = select(marked && p.reset == 0, uint2(kDynamicFrames), ages);
    if ((smooth >= kDirectMarks || brightened >= kBrightenedMarks) && p.reset == 0 && !shadowsMove(ages.x))
    {
        ages.x = kSmoothFrames;
    }
    // The light is new here, and still from now on: its history starts over instead of growing out of the
    // dark one, which took 100 frames. The light that it reflects follows over some frames.
    if (uncovered >= kDirectMarks && p.reset == 0 && !shadowsMove(ages.x))
    {
        ages = uint2(kUncoveredAge, kDynamicFrames);
    }
    ages = max(ages, switched);
    gStorageTextures[p.ageOut][id.xy] = float4(packAges(ages), 0.0, 0.0, 0.0);
}
