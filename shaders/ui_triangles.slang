// SPDX-License-Identifier: Apache-2.0
// Triangle lists of the debug overlay (docs/ui.md §7), blended into UIColorAndAlpha: premultiplied
// linear Rec.709, 1.0 = paper white. One draw per clip rectangle and texture.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/ui.slang";
import "common/color.slang";

[[vk::push_constant]] ConstantBuffer<UiTriangleParams> gParams;

struct VertexOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
    float4 color : TEXCOORD1; // Linear, straight alpha.
};

[shader("mesh")]
[numthreads(kUiTrianglesPerGroup, 1, 1)]
[outputtopology("triangle")]
void uiTriangleMeshMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex,
                        out vertices VertexOut vertices[kUiTrianglesPerGroup * 3],
                        out indices uint3 triangles[kUiTrianglesPerGroup])
{
    uint first = group.x * kUiTrianglesPerGroup;
    uint count = min(gParams.triangleCount - first, kUiTrianglesPerGroup);
    SetMeshOutputCounts(count * 3, count);
    if (lane >= count)
    {
        return;
    }
    for (uint corner = 0; corner < 3; ++corner)
    {
        UiVertex vertex = gParams.vertices[gParams.indices[(first + lane) * 3 + corner]];
        float4 color = float4((vertex.color >> uint4(0, 8, 16, 24)) & 0xFFu) / 255.0;
        VertexOut result;
        result.position = float4(vertex.position / float2(gParams.extent) * 2.0 - 1.0, 0.0, 1.0);
        result.uv = vertex.uv;
        result.color = float4(srgbDecode(color.rgb), color.a);
        vertices[lane * 3 + corner] = result;
    }
    triangles[lane] = lane * 3 + uint3(0, 1, 2);
}

[shader("fragment")]
float4 uiTriangleFragmentMain(VertexOut input) : SV_Target0
{
    float2 p = input.position.xy;
    if (any(p < gParams.clip.min) || any(p >= gParams.clip.max))
    {
        discard;
    }
    float4 color = input.color * gSampledTextures[gParams.texture].SampleLevel(
        gSamplers[gParams.sampler], input.uv, 0.0);
    return float4(color.rgb * color.a, color.a);
}
