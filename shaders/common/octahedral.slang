// SPDX-License-Identifier: Apache-2.0
// Unit vectors in 32 bits.

uint packOctahedral(float3 n)
{
    float2 p = n.xy / (abs(n.x) + abs(n.y) + abs(n.z));
    if (n.z < 0.0)
    {
        p = (1.0 - abs(p.yx)) * select(p >= 0.0, float2(1.0), float2(-1.0));
    }
    uint2 q = uint2(int2(round(clamp(p, -1.0, 1.0) * 32767.0)) & 0xFFFF);
    return q.x | (q.y << 16);
}

// The direction of a packed normal, of length 0.57 to 1.
float3 octahedralAxis(uint packed)
{
    int2 q = int2(int(packed << 16) >> 16, int(packed) >> 16);
    float2 p = float2(q) / 32767.0;
    float3 n = float3(p, 1.0 - abs(p.x) - abs(p.y));
    float t = saturate(-n.z);
    n.xy += select(n.xy >= 0.0, float2(-t), float2(t));
    return n;
}

float3 unpackOctahedral(uint packed)
{
    return normalize(octahedralAxis(packed));
}
