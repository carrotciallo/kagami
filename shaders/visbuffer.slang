// SPDX-License-Identifier: Apache-2.0
// Mesh-shaded Visibility Buffer (Charter §9.1). Task workgroups cull up to kTaskMeshlets meshlets
// of one instance against the view frustum and their normal cones; mesh workgroups emit one
// meshlet each. The fragment stage writes (instance, meshlet << kTriangleBits | triangle),
// Reverse-Z depth (fixed function), motion vectors in pixels and the reactive mask.

import "kagami/shader_lib/scene.slang";
import "common/geometry.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<VisBufferParams> gParams;

struct Payload
{
    uint instance;
    uint meshlets[kTaskMeshlets];
};

groupshared Payload gPayload;
groupshared uint gVisibleCount;

bool meshletVisible(FrameConstants* frame, InstanceRecord instance, Meshlet meshlet)
{
    float3x4 m = instance.objectToWorld;
    float3 center = transformPoint(m, meshlet.center);
    float scale = sqrt(max(max(dot(m._m00_m10_m20, m._m00_m10_m20), dot(m._m01_m11_m21, m._m01_m11_m21)),
                           dot(m._m02_m12_m22, m._m02_m12_m22)));
    float radius = meshlet.radius * scale;
    for (uint i = 0; i < 5; ++i)
    {
        float4 plane = frame.frustumPlanes[i];
        if (dot(plane.xyz, center) + plane.w < -radius)
        {
            return false;
        }
    }
    // Backface cone (meshopt_computeMeshletBounds); the camera is at the origin. A cutoff of 1
    // marks a cone too wide to cull.
    if (meshlet.coneCutoff < 1.0)
    {
        float3 apex = transformPoint(m, meshlet.coneApex);
        float apexLen2 = dot(apex, apex);
        if (apexLen2 > 0.0)
        {
            float3 axis = normalize(mul(instance.normalToWorld, meshlet.coneAxis));
            if (dot(apex / sqrt(apexLen2), axis) >= meshlet.coneCutoff)
            {
                return false;
            }
        }
    }
    return true;
}

[shader("amplification")]
[numthreads(kTaskMeshlets, 1, 1)]
void taskMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    FrameConstants* frame = gParams.frame;
    TaskItem item = frame.tasks[group.x];
    InstanceRecord instance = frame.instances[item.instance];
    MeshRecord mesh = frame.meshes[instance.mesh];
    if (lane == 0)
    {
        gVisibleCount = 0;
        gPayload.instance = item.instance;
    }
    GroupMemoryBarrierWithGroupSync();

    uint meshlet = item.meshletBase + lane;
    if (meshlet < mesh.meshletCount && meshletVisible(frame, instance, mesh.meshlets[meshlet]))
    {
        uint slot;
        InterlockedAdd(gVisibleCount, 1u, slot);
        gPayload.meshlets[slot] = meshlet;
    }
    GroupMemoryBarrierWithGroupSync();
    DispatchMesh(gVisibleCount, 1, 1, gPayload);
}

// The VisBuffer id travels as a flat per-vertex (instance, meshlet << kTriangleBits) plus the
// built-in primitive id: user per-primitive attributes hit slang#7019 (fragment inputs lack the
// PerPrimitiveEXT decoration).
struct VertexOut
{
    float4 position : SV_Position;
    float4 prevClip : TEXCOORD0;
    nointerpolation uint2 id : TEXCOORD1;
};

struct PrimitiveOut
{
    uint triangle : SV_PrimitiveID;
};

[shader("mesh")]
[numthreads(kMeshletMaxVertices, 1, 1)]
[outputtopology("triangle")]
void meshMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex, in payload Payload payload,
              out vertices VertexOut vertices[kMeshletMaxVertices],
              out indices uint3 triangles[kMeshletMaxTriangles],
              out primitives PrimitiveOut primitives[kMeshletMaxTriangles])
{
    FrameConstants* frame = gParams.frame;
    uint meshletIndex = payload.meshlets[group.x];
    InstanceRecord instance = frame.instances[payload.instance];
    MeshRecord mesh = frame.meshes[instance.mesh];
    Meshlet meshlet = mesh.meshlets[meshletIndex];
    SetMeshOutputCounts(meshlet.vertexCount, meshlet.triangleCount);

    if (lane < meshlet.vertexCount)
    {
        float3 p = mesh.vertices[mesh.meshletVertices[meshlet.vertexOffset + lane]].position;
        vertices[lane].position = mul(frame.viewProjection, float4(transformPoint(instance.objectToWorld, p), 1.0));
        vertices[lane].prevClip =
            mul(frame.prevViewProjection, float4(transformPoint(instance.prevObjectToWorld, p), 1.0));
        vertices[lane].id = uint2(payload.instance, meshletIndex << kTriangleBits);
    }
    for (uint t = lane; t < meshlet.triangleCount; t += kMeshletMaxVertices)
    {
        uint packed = mesh.meshletTriangles[meshlet.triangleOffset + t];
        triangles[t] = uint3(packed & 0xFFu, (packed >> 8) & 0xFFu, (packed >> 16) & 0xFFu);
        primitives[t].triangle = t;
    }
}

struct FragmentOut
{
    uint2 visibility : SV_Target0;
    float2 motion : SV_Target1; // Previous minus current pixel position.
    float reactive : SV_Target2;
};

[shader("fragment")]
FragmentOut fragmentMain(VertexOut vertex, uint triangle : SV_PrimitiveID)
{
    FrameConstants* frame = gParams.frame;
    FragmentOut result;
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
    // No reactive-mask producers yet (docs/prototype.md §6): the mask is written, never read.
    result.reactive = 0.0;
    return result;
}
