// SPDX-License-Identifier: Apache-2.0
// Render-graph overlap test: a bounded arithmetic loop (an LCG per thread) that keeps a queue
// busy for a few milliseconds. The iteration count is small enough to finish far below any
// driver timeout.

struct BusyLoopParams
{
    uint* output;
    uint iterations;
    uint count;
};

[[vk::push_constant]] ConstantBuffer<BusyLoopParams> gParams;

[shader("compute")]
[numthreads(64, 1, 1)]
void computeMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gParams.count)
    {
        return;
    }
    uint value = id.x;
    for (uint i = 0; i < gParams.iterations; ++i)
    {
        value = value * 1664525u + 1013904223u;
    }
    gParams.output[id.x] = value;
}
