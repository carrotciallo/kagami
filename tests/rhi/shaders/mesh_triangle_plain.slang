// SPDX-License-Identifier: Apache-2.0
// Diagnostic for issue #231: mesh_triangle.slang without the user-defined varying.

struct VertexOut
{
    float4 position : SV_Position;
};

[shader("mesh")]
[numthreads(1, 1, 1)]
[outputtopology("triangle")]
void meshMain(out indices uint3 triangles[1], out vertices VertexOut vertices[3])
{
    SetMeshOutputCounts(3, 1);
    vertices[0].position = float4(-0.5, 0.5, 0.5, 1.0);
    vertices[1].position = float4(0.5, 0.5, 0.5, 1.0);
    vertices[2].position = float4(0.0, -0.5, 0.5, 1.0);
    triangles[0] = uint3(0, 1, 2);
}

[shader("fragment")]
float4 fragmentMain() : SV_Target0
{
    return float4(1.0, 0.0, 0.0, 1.0);
}
