// SPDX-License-Identifier: Apache-2.0
// Mesh-shaded Visibility Buffer (Charter §9.1). instance_cull.slang and meshlet_cull.slang list the
// visible meshlets of each draw; mesh workgroups emit one meshlet each. The fragment stage writes
// (instance, meshlet << kTriangleBits | triangle) and Reverse-Z depth (fixed function). The resolve
// pass writes opaque motion and initializes the reactive mask. Two pipelines share the module
// (docs/rendering.md §8.1, §8.2): opaque instances use meshMain / fragmentMain; alpha-cutout instances
// use meshMaskedMain / fragmentMaskedMain, which carries texture coordinates and discards below the
// cutoff. Each is drawn twice per frame, back-face culled for single-sided and unculled for
// double-sided instances, over its own meshlet list. The translucent prepass uses
// meshTranslucentMain / fragmentTranslucentMain.

import "kagami/shader_lib/scene.slang";
import "common/geometry.slang";
import "common/material.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<VisBufferParams> gParams;

// The meshlet that workgroup `group` draws: false past the end of the list and for a culled entry.
bool listedMeshlet(uint3 group, out uint instance, out uint meshlet)
{
    instance = 0;
    meshlet = 0;
    uint index = group.y * kMeshGroupRow + group.x;
    uint entry = index < *gParams.length ? gParams.meshlets[index] : kNoMeshlet;
    if (entry == kNoMeshlet)
    {
        return false;
    }
    TaskItem item = gParams.frame.tasks[entry / kTaskMeshlets];
    instance = item.instance;
    meshlet = item.meshletBase + entry % kTaskMeshlets;
    return true;
}

// The VisBuffer id travels as a flat per-vertex (instance, meshlet << kTriangleBits) plus the
// built-in primitive id: user per-primitive attributes hit slang#7019 (fragment inputs lack the
// PerPrimitiveEXT decoration).
struct VertexOut
{
    float4 position : SV_Position;
    nointerpolation uint2 id : TEXCOORD1;
};

struct TranslucentVertexOut
{
    float4 position : SV_Position;
    float4 prevClip : TEXCOORD0;
    nointerpolation uint2 id : TEXCOORD1;
};

// Alpha-cutout instances also interpolate the texture coordinate for the coverage test.
struct MaskedVertexOut
{
    float4 position : SV_Position;
    nointerpolation uint2 id : TEXCOORD1;
    float2 uv : TEXCOORD2;
};

struct PrimitiveOut
{
    uint triangle : SV_PrimitiveID;
};

// Opaque and masked draws need this frame's position only; resolve reconstructs motion.
float4 clipPosition(FrameConstants* frame, InstanceRecord instance, MeshVertex v)
{
    return mul(frame.viewProjection, float4(transformPoint(instance.objectToWorld, v.position), 1.0));
}

uint3 meshletTriangle(MeshRecord mesh, Meshlet meshlet, uint t)
{
    uint packed = mesh.meshletTriangles[meshlet.triangleOffset + t];
    return uint3(packed & 0xFFu, (packed >> 8) & 0xFFu, (packed >> 16) & 0xFFu);
}

[shader("mesh")]
[numthreads(kMeshletMaxVertices, 1, 1)]
[outputtopology("triangle")]
void meshMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex,
              out vertices VertexOut vertices[kMeshletMaxVertices],
              out indices uint3 triangles[kMeshletMaxTriangles],
              out primitives PrimitiveOut primitives[kMeshletMaxTriangles])
{
    FrameConstants* frame = gParams.frame;
    uint instanceIndex;
    uint meshletIndex;
    if (!listedMeshlet(group, instanceIndex, meshletIndex))
    {
        SetMeshOutputCounts(0, 0);
        return;
    }
    InstanceRecord instance = frame.instances[instanceIndex];
    MeshRecord mesh = frame.meshes[instance.mesh];
    Meshlet meshlet = mesh.meshlets[meshletIndex];
    SetMeshOutputCounts(meshlet.vertexCount, meshlet.triangleCount);

    if (lane < meshlet.vertexCount)
    {
        uint index = mesh.meshletVertices[meshlet.vertexOffset + lane];
        vertices[lane].position = clipPosition(frame, instance, mesh.vertices[index]);
        vertices[lane].id = uint2(instanceIndex, meshletIndex << kTriangleBits);
    }
    for (uint t = lane; t < meshlet.triangleCount; t += kMeshletMaxVertices)
    {
        triangles[t] = meshletTriangle(mesh, meshlet, t);
        primitives[t].triangle = t;
    }
}

[shader("mesh")]
[numthreads(kMeshletMaxVertices, 1, 1)]
[outputtopology("triangle")]
void meshTranslucentMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex,
                         out vertices TranslucentVertexOut vertices[kMeshletMaxVertices],
                         out indices uint3 triangles[kMeshletMaxTriangles],
                         out primitives PrimitiveOut primitives[kMeshletMaxTriangles])
{
    FrameConstants* frame = gParams.frame;
    uint instanceIndex;
    uint meshletIndex;
    if (!listedMeshlet(group, instanceIndex, meshletIndex))
    {
        SetMeshOutputCounts(0, 0);
        return;
    }
    InstanceRecord instance = frame.instances[instanceIndex];
    MeshRecord mesh = frame.meshes[instance.mesh];
    Meshlet meshlet = mesh.meshlets[meshletIndex];
    SetMeshOutputCounts(meshlet.vertexCount, meshlet.triangleCount);

    if (lane < meshlet.vertexCount)
    {
        uint index = mesh.meshletVertices[meshlet.vertexOffset + lane];
        vertices[lane].position = clipPosition(frame, instance, mesh.vertices[index]);
        vertices[lane].prevClip = mul(frame.prevViewProjection,
                                     float4(transformPoint(instance.prevObjectToWorld, previousPosition(mesh, index)), 1.0));
        vertices[lane].id = uint2(instanceIndex, meshletIndex << kTriangleBits);
    }
    for (uint t = lane; t < meshlet.triangleCount; t += kMeshletMaxVertices)
    {
        triangles[t] = meshletTriangle(mesh, meshlet, t);
        primitives[t].triangle = t;
    }
}

[shader("mesh")]
[numthreads(kMeshletMaxVertices, 1, 1)]
[outputtopology("triangle")]
void meshMaskedMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex,
                    out vertices MaskedVertexOut vertices[kMeshletMaxVertices],
                    out indices uint3 triangles[kMeshletMaxTriangles],
                    out primitives PrimitiveOut primitives[kMeshletMaxTriangles])
{
    FrameConstants* frame = gParams.frame;
    uint instanceIndex;
    uint meshletIndex;
    if (!listedMeshlet(group, instanceIndex, meshletIndex))
    {
        SetMeshOutputCounts(0, 0);
        return;
    }
    InstanceRecord instance = frame.instances[instanceIndex];
    MeshRecord mesh = frame.meshes[instance.mesh];
    Meshlet meshlet = mesh.meshlets[meshletIndex];
    SetMeshOutputCounts(meshlet.vertexCount, meshlet.triangleCount);

    if (lane < meshlet.vertexCount)
    {
        uint index = mesh.meshletVertices[meshlet.vertexOffset + lane];
        MeshVertex v = mesh.vertices[index];
        vertices[lane].position = clipPosition(frame, instance, v);
        vertices[lane].uv = v.uv;
        vertices[lane].id = uint2(instanceIndex, meshletIndex << kTriangleBits);
    }
    for (uint t = lane; t < meshlet.triangleCount; t += kMeshletMaxVertices)
    {
        triangles[t] = meshletTriangle(mesh, meshlet, t);
        primitives[t].triangle = t;
    }
}

[shader("fragment")]
uint2 fragmentMain(VertexOut vertex, uint triangle : SV_PrimitiveID) : SV_Target0
{
    return uint2(vertex.id.x, vertex.id.y | triangle);
}

struct TranslucentOut
{
    uint2 visibility : SV_Target0;
    float2 motion : SV_Target1;
};

// Translucent prepass (docs/rendering.md §9.2): the visibility and motion of the nearest
// refracting surface, whose depth joins the opaque depth. translucent.slang's resolve shades it;
// the translucent denoiser and TAAU reproject it with its motion.
[shader("fragment")]
TranslucentOut fragmentTranslucentMain(TranslucentVertexOut vertex, uint triangle : SV_PrimitiveID)
{
    FrameConstants* frame = gParams.frame;
    TranslucentOut result;
    result.visibility = uint2(vertex.id.x, vertex.id.y | triangle);
    if (vertex.prevClip.w > 0.0)
    {
        float2 prevNdc = vertex.prevClip.xy / vertex.prevClip.w;
        float2 prevPixel = (prevNdc * 0.5 + 0.5) * float2(frame.extent);
        // Unjittered on both sides (docs/rendering.md §7.1): this fragment samples position + jitter.
        result.motion = prevPixel - (vertex.position.xy + frame.jitter);
    }
    else
    {
        // Point was behind the previous camera: push previous pixel out of bounds so temporal
        // accumulation rejects history without dividing by a non-positive w.
        result.motion = -vertex.position.xy - float2(1.0);
    }
    return result;
}

// Alpha cutout (docs/rendering.md §8.2): base-color alpha below the material's cutoff discards,
// so depth and the VisBuffer keep the surface behind.
[shader("fragment")]
uint2 fragmentMaskedMain(MaskedVertexOut vertex, uint triangle : SV_PrimitiveID) : SV_Target0
{
    FrameConstants* frame = gParams.frame;
    MaterialRecord m = frame.materials[frame.instances[vertex.id.x].material];
    if (baseColorAlpha(m, vertex.uv, ddx(vertex.uv), ddy(vertex.uv), 0.0) < alphaCutoff(m))
    {
        discard;
    }
    return uint2(vertex.id.x, vertex.id.y | triangle);
}
