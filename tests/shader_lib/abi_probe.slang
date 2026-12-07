// SPDX-License-Identifier: Apache-2.0
// Slang side of the C++/Slang ABI probe (tests/shader_lib/abi_probe.hpp). The field set covers
// the cases where `scalar` and `std430` layouts disagree (float3 after float, float3 array
// stride, nested structs, a struct ending in float3, nested arrays, float3x3 rows, matrices)
// plus 64-bit device addresses.

struct AbiInner
{
    float a;
    float3 b;
};

struct AbiTail
{
    float3 p;
};

struct AbiAddress
{
    uint64_t address;
    uint count;
    uint padding;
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

struct AbiProbe2
{
    AbiTail tailStruct;
    float afterTail;
    float3 grid[2][2];
    float3x3 basis;
    uint beforeAddress;
    AbiAddress addr;
    uint afterAddress;
    uint padding;
};

// Hazard documented in shader_lib/types.hpp: implicit tail padding. C++ rounds the size of this
// struct up to 16; Slang's scalar layout does not. The test asserts that they disagree.
struct AbiTailPadded
{
    uint64_t address;
    uint count;
};

// Entry point so the build-time Slang -> SPIR-V rule is exercised on this file.
[shader("compute")]
[numthreads(1, 1, 1)]
void writeProbe(uniform AbiProbe* probe, uniform AbiProbe2* probe2, uniform AbiTailPadded* padded)
{
    probe.tail = 1;
    probe2.afterAddress = 2;
    padded.count = 3;
}
