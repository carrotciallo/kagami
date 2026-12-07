// SPDX-License-Identifier: Apache-2.0
// Per-pixel random numbers: a PCG hash seeded from the pixel and frame index. GPU sampling noise
// is never part of the deterministic simulation state (Charter §4).

uint pcgHash(uint value)
{
    uint state = value * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

struct Random
{
    uint state;

    __init(uint2 pixel, uint frame, uint stream)
    {
        state = pcgHash(pixel.x ^ pcgHash(pixel.y ^ pcgHash(frame ^ pcgHash(stream))));
    }

    // Uniform in [0, 1).
    [mutating]
    float next()
    {
        state = pcgHash(state);
        return float(state >> 8) * (1.0 / 16777216.0);
    }

    [mutating]
    float2 next2()
    {
        float a = next();
        return float2(a, next());
    }
};
