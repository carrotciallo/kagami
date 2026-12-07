// SPDX-License-Identifier: Apache-2.0
// Phase 2 exit test: reads a buffer uploaded on the transfer queue and writes value * 3 + 1 for
// each element, proving the consumer queue sees the uploaded data.

struct BufferChecksumParams
{
    uint* input;
    uint* output;
    uint count;
};

[[vk::push_constant]] ConstantBuffer<BufferChecksumParams> gParams;

[shader("compute")]
[numthreads(64, 1, 1)]
void computeMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gParams.count)
    {
        return;
    }
    gParams.output[id.x] = gParams.input[id.x] * 3 + 1;
}
