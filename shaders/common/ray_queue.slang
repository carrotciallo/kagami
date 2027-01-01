// SPDX-License-Identifier: Apache-2.0
// A kernel that follows all kinds of rays holds so many registers that few of its threads run at once, and each ray
// costs it dozens of times what the trace does (docs/rendering.md §5.2). So three kernels share the rays of a pass. Quick
// ones finish what other passes have the light of already and queue the rest, by pixel, for the kernel that follows:
// it starts the ray anew with the same random numbers.
// A queue: for the pixels of each of the others the three group counts of its indirect dispatch and their number, then
// how many pixels there is room for, and the pixels: Tier.Shade's from the front, Tier.Full's from the back.

import "kagami/shader_lib/passes.slang";

enum Tier
{
    Quick,
    Shade, // Lights the end of the ray, where its material is not extended, behind smooth glass at most.
    Full,  // Knows all materials.
}

static const uint kQueueGroup = 64; // Threads of a group of the last two.
static const uint kQueueRoom = 8;

uint queueList(Tier tier)
{
    return tier == Tier.Shade ? 0 : 4;
}

uint queuePlace(uint* queue, Tier tier, uint index)
{
    return kRayQueueHeader + (tier == Tier.Shade ? index : queue[kQueueRoom] - 1 - index);
}

void enqueue(uint* queue, Tier tier, uint2 pixel)
{
    uint list = queueList(tier);
    uint index;
    InterlockedAdd(queue[list + 3], 1u, index);
    if (index % kQueueGroup == 0)
    {
        InterlockedAdd(queue[list], 1u);
    }
    queue[queuePlace(queue, tier, index)] = pixel.x | (pixel.y << 16);
}

bool dequeue(uint* queue, Tier tier, uint thread, out uint2 pixel)
{
    pixel = uint2(0);
    if (thread >= queue[queueList(tier) + 3])
    {
        return false;
    }
    uint packed = queue[queuePlace(queue, tier, thread)];
    pixel = uint2(packed & 0xFFFFu, packed >> 16);
    return true;
}
