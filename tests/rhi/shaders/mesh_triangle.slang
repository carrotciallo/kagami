// SPDX-License-Identifier: Apache-2.0
// Phase 2 exit test: one triangle emitted by a mesh shader, no vertex input.

struct VertexOut
{
    float4 position : SV_Position;
    float3 color : COLOR0;
};

[shader("mesh")]
[numthreads(1, 1, 1)]
[outputtopology("triangle")]
void meshMain(out indices uint3 triangles[1], out vertices VertexOut vertices[3])
{
    SetMeshOutputCounts(3, 1);
    // Vulkan clip space: NDC +Y points down (the RHI uses the standard viewport), so the apex
    // at y = -0.5 is at the top of the image.
    vertices[0].position = float4(-0.5, 0.5, 0.5, 1.0);
    vertices[1].position = float4(0.5, 0.5, 0.5, 1.0);
    vertices[2].position = float4(0.0, -0.5, 0.5, 1.0);
    vertices[0].color = float3(1.0, 0.0, 0.0);
    vertices[1].color = float3(1.0, 0.0, 0.0);
    vertices[2].color = float3(1.0, 0.0, 0.0);
    triangles[0] = uint3(0, 1, 2);
}

[shader("fragment")]
float4 fragmentMain(VertexOut input) : SV_Target0
{
    return float4(input.color, 1.0);
}
