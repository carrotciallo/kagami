// SPDX-License-Identifier: Apache-2.0
// Indirect commands (docs/geometry.md §4.1, §10): a compute pass writes dispatch arguments, mesh
// draw records and a draw count; the indirect dispatch and the count draw consume them.

struct IndirectParams
{
    uint* args;   // [0..2] dispatch, [3..5] draw 0, [6..8] draw 1, [9] draw count
    uint* groups; // one entry per dispatched group
};

[[vk::push_constant]] ConstantBuffer<IndirectParams> gParams;

[shader("compute")]
[numthreads(1, 1, 1)]
void writeArgs()
{
    gParams.args[0] = 3; // dispatch: 3 groups
    gParams.args[1] = 1;
    gParams.args[2] = 1;
    gParams.args[3] = 2; // draw 0: columns 0 and 1
    gParams.args[4] = 1;
    gParams.args[5] = 1;
    gParams.args[6] = 4; // draw 1: must not run, the count is 1
    gParams.args[7] = 1;
    gParams.args[8] = 1;
    gParams.args[9] = 1;
}

[shader("compute")]
[numthreads(1, 1, 1)]
void markGroups(uint3 group : SV_GroupID)
{
    gParams.groups[group.x] = group.x + 1;
}

struct VertexOut
{
    float4 position : SV_Position;
};

// Group g fills column g of four with two triangles.
[shader("mesh")]
[numthreads(1, 1, 1)]
[outputtopology("triangle")]
void meshMain(uint3 group : SV_GroupID, out indices uint3 triangles[2], out vertices VertexOut vertices[4])
{
    SetMeshOutputCounts(4, 2);
    float x0 = -1.0 + 0.5 * float(group.x);
    float x1 = x0 + 0.5;
    vertices[0].position = float4(x0, -1.0, 0.5, 1.0);
    vertices[1].position = float4(x1, -1.0, 0.5, 1.0);
    vertices[2].position = float4(x0, 1.0, 0.5, 1.0);
    vertices[3].position = float4(x1, 1.0, 0.5, 1.0);
    triangles[0] = uint3(0, 1, 2);
    triangles[1] = uint3(1, 3, 2);
}

[shader("fragment")]
float4 fragmentMain(VertexOut input) : SV_Target0
{
    return float4(1.0, 0.0, 0.0, 1.0);
}
