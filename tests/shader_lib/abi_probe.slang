// SPDX-License-Identifier: Apache-2.0
// Slang side of the C++/Slang ABI probe (tests/shader_lib/abi_probe.hpp). The field set covers
// the cases where `scalar` and `std430` layouts disagree: float3 after float, float3 array
// stride, nested structs and matrices.

struct AbiInner
{
    float a;
    float3 b;
};

struct AbiProbe
{
    float f;
    float3 v;
    float3 arr[2];
    AbiInner inner;
    float3x4 t;
    float4x4 m;
    uint tail;
};

// Entry point so the build-time Slang -> SPIR-V rule is exercised on this file.
[shader("compute")]
[numthreads(1, 1, 1)]
void writeProbe(uniform AbiProbe* probe)
{
    probe.tail = 1;
}
