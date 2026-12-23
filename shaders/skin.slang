// SPDX-License-Identifier: Apache-2.0
// GPU skinning (docs/animation.md §4.1), one thread per vertex: linear blend skinning by up to four
// joints. Writes the posed vertices that every shader reads through the instance's MeshRecord, last
// frame's positions from last frame's palette, and the positions its BLAS is built from.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<SkinParams> gParams;

// Rows of an affine transform.
struct Rows
{
    float4 x;
    float4 y;
    float4 z;
};

Rows blend(float4* palette, uint4 joints, float4 weights)
{
    Rows m;
    m.x = float4(0.0);
    m.y = float4(0.0);
    m.z = float4(0.0);
    for (uint i = 0; i < 4; ++i)
    {
        if (weights[i] == 0.0) // its joint may lie past the end of the palette
        {
            continue;
        }
        uint row = joints[i] * 3;
        m.x += palette[row] * weights[i];
        m.y += palette[row + 1] * weights[i];
        m.z += palette[row + 2] * weights[i];
    }
    return m;
}

float3 transformedPoint(Rows m, float3 p)
{
    float4 h = float4(p, 1.0);
    return float3(dot(m.x, h), dot(m.y, h), dot(m.z, h));
}

// `v` normalized, or as it is without a direction (a joint scaled to zero).
float3 unit(float3 v)
{
    float length2 = dot(v, v);
    return length2 > 0.0 ? v / sqrt(length2) : v;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void skinMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gParams.vertexCount)
    {
        return;
    }
    SkinInfluence influence = gParams.influences[id.x];
    uint2 j = influence.joints;
    uint2 w = influence.weights;
    uint4 joints = uint4(j.x & 0xFFFFu, j.x >> 16, j.y & 0xFFFFu, j.y >> 16);
    float4 weights = float4(uint4(w.x & 0xFFFFu, w.x >> 16, w.y & 0xFFFFu, w.y >> 16)) / 65535.0;

    MeshVertex v = gParams.vertices[id.x];
    float3 bind = v.position;
    Rows m = blend(gParams.palette, joints, weights);
    v.position = transformedPoint(m, bind);
    // Normals take the cofactor matrix, the inverse transpose times the determinant: a mirroring
    // joint flips them with the winding of the triangles, and none has to be invertible.
    float3 n = v.normal;
    v.normal = unit(float3(dot(cross(m.y.xyz, m.z.xyz), n), dot(cross(m.z.xyz, m.x.xyz), n),
                           dot(cross(m.x.xyz, m.y.xyz), n)));
    float3 t = v.tangent.xyz;
    v.tangent.xyz = unit(float3(dot(m.x.xyz, t), dot(m.y.xyz, t), dot(m.z.xyz, t)));
    gParams.posed[id.x] = v;
    gParams.positions[id.x] = v.position;
    gParams.previousPositions[id.x] = transformedPoint(blend(gParams.previousPalette, joints, weights), bind);
}
