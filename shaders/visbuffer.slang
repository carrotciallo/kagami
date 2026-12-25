// SPDX-License-Identifier: Apache-2.0
// Mesh-shaded Visibility Buffer (Charter §9.1). instance_cull.slang fills the task list and the
// indirect group counts. Task workgroups cull up to kTaskMeshlets meshlets
// of one instance against the view frustum and, for single-sided materials, their normal cones,
// and in the two-phase occlusion cull (docs/geometry.md §4.2) against last frame's visibility
// bits (phase 1) or the Hi-Z (phase 2, which rewrites the bits); mesh workgroups emit one
// meshlet each. The fragment stage writes (instance, meshlet <<
// kTriangleBits | triangle) and Reverse-Z depth (fixed function). The resolve pass
// writes opaque motion and initializes the reactive mask. Two pipelines share the module
// (docs/rendering.md §8.1, §8.2): opaque instances use meshMain / fragmentMain; alpha-cutout instances use meshMaskedMain /
// fragmentMaskedMain, which carries texture coordinates and discards below the cutoff. Each is
// drawn twice per frame, back-face culled for single-sided and unculled for double-sided
// instances, over its own range of the task list. The translucent prepass uses meshTranslucentMain /
// fragmentTranslucentMain.

import "kagami/shader_lib/scene.slang";
import "common/geometry.slang";
import "common/material.slang";
import "common/occlusion.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<VisBufferParams> gParams;

struct Payload
{
    uint instance;
    uint meshlets[kTaskMeshlets];
};

groupshared Payload gPayload;
groupshared uint gVisibleCount;
groupshared uint gVisibleBits;

// Cluster LOD selection (docs/geometry.md §4.3): a cluster draws when its own error projects to at
// most the threshold and its parent's to more. Both tests use the group bounds the cluster shares
// with its siblings, so the cut has no cracks; errors are monotonic up the DAG, so exactly one
// cluster over each part of the surface passes. lodScale 0 keeps level 0. Without the fine page
// (docs/geometry.md §4.3, streaming clamp) the records make fine clusters fail and the finest
// coarse ones pass their own test: errors of FLT_MAX and below 0.
bool clusterSelected(FrameConstants* frame, MeshRecord mesh, uint index, float3x4 m, float scale)
{
    if (mesh.clusterLods == nullptr)
    {
        return true;
    }
    if (gParams.lodScale == 0.0)
    {
        return index < mesh.level0Meshlets && mesh.clusterLods[index].error <= 0.0;
    }
    ClusterLod c = mesh.clusterLods[index];
    float zNear = -frame.frustumPlanes[4].w;
    float k = gParams.lodScale * scale;
    float own = frame.orthographicDistance;
    float parent = own;
    if (!orthographic(frame))
    {
        own = max(length(transformPoint(m, c.center)) - c.radius * scale, zNear);
        parent = max(length(transformPoint(m, c.parentCenter)) - c.parentRadius * scale, zNear);
    }
    return c.error * k <= own && c.parentError * k > parent;
}

// Meshlet bounds and cones hold for the bind pose only: a skinned instance's meshlets take the
// sphere around the posed mesh and no cone test (docs/animation.md §4.2).
bool meshletVisible(FrameConstants* frame, InstanceRecord instance, MeshRecord mesh, Meshlet meshlet,
                    bool doubleSided, bool testOcclusion)
{
    float3x4 m = instance.objectToWorld;
    if (skinned(mesh))
    {
        meshlet.center = mesh.boundsCenter;
        meshlet.radius = mesh.boundsRadius;
        meshlet.coneCutoff = 1.0;
    }
    float3 center = transformPoint(m, meshlet.center);
    float radius = meshlet.radius * maxScale(m);
    if (!sphereInFrustum(frame, center, radius))
    {
        return false;
    }
    // Backface cone (meshopt_computeMeshletBounds); the viewer is at the origin, or far along eye.xyz. A cutoff of 1
    // marks a cone too wide to cull. Double-sided meshlets show their back faces.
    if (!doubleSided && meshlet.coneCutoff < 1.0)
    {
        float3 apex = orthographic(frame) ? -frame.eye.xyz : transformPoint(m, meshlet.coneApex);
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
    return !testOcclusion || !sphereOccluded(frame, gParams.occlusion, center, radius);
}

[shader("amplification")]
[numthreads(kTaskMeshlets, 1, 1)]
void taskMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    FrameConstants* frame = gParams.frame;
    TaskItem item = frame.tasks[gParams.taskBase + group.x];
    InstanceRecord instance = frame.instances[item.instance];
    MeshRecord mesh = frame.meshes[instance.mesh];
    bool doubleSided = (frame.materials[instance.material].flags & kMaterialDoubleSided) != 0;
    if (lane == 0)
    {
        gVisibleCount = 0;
        gVisibleBits = 0;
        gPayload.instance = item.instance;
    }
    GroupMemoryBarrierWithGroupSync();

    // kTaskMeshlets == 32: one visibility word per task item, one bit per lane.
    uint phase = gParams.occlusion.phase;
    uint bit = 1u << lane;
    uint word = phase == kCullFrustum ? 0 : gParams.occlusion.visibility[item.visibility];
    uint meshlet = item.meshletBase + lane;
    bool visible = meshlet < mesh.meshletCount && (phase != kCullPhase1 || (word & bit) != 0) &&
                   clusterSelected(frame, mesh, meshlet, instance.objectToWorld, maxScale(instance.objectToWorld)) &&
                   meshletVisible(frame, instance, mesh, mesh.meshlets[meshlet], doubleSided, phase == kCullPhase2);
    bool draw = visible;
    if (phase == kCullPhase2)
    {
        // Phase 1 drew the meshlets whose bit was set if it drew the instance.
        draw = visible && !(item.drawn != 0 && (word & bit) != 0);
        if (visible)
        {
            InterlockedOr(gVisibleBits, bit);
        }
    }
    if (draw)
    {
        uint slot;
        InterlockedAdd(gVisibleCount, 1u, slot);
        gPayload.meshlets[slot] = meshlet;
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0 && phase == kCullPhase2)
    {
        gParams.occlusion.visibility[item.visibility] = gVisibleBits;
    }
    if (lane == 0 && gVisibleCount != 0 && gParams.drawnMeshlets != nullptr)
    {
        InterlockedAdd(*gParams.drawnMeshlets, gVisibleCount);
    }
    DispatchMesh(gVisibleCount, 1, 1, gPayload);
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
        uint index = mesh.meshletVertices[meshlet.vertexOffset + lane];
        vertices[lane].position = clipPosition(frame, instance, mesh.vertices[index]);
        vertices[lane].id = uint2(payload.instance, meshletIndex << kTriangleBits);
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
void meshTranslucentMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex, in payload Payload payload,
                         out vertices TranslucentVertexOut vertices[kMeshletMaxVertices],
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
        uint index = mesh.meshletVertices[meshlet.vertexOffset + lane];
        vertices[lane].position = clipPosition(frame, instance, mesh.vertices[index]);
        vertices[lane].prevClip = mul(frame.prevViewProjection,
                                     float4(transformPoint(instance.prevObjectToWorld, previousPosition(mesh, index)), 1.0));
        vertices[lane].id = uint2(payload.instance, meshletIndex << kTriangleBits);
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
void meshMaskedMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex, in payload Payload payload,
                    out vertices MaskedVertexOut vertices[kMeshletMaxVertices],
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
        uint index = mesh.meshletVertices[meshlet.vertexOffset + lane];
        MeshVertex v = mesh.vertices[index];
        vertices[lane].position = clipPosition(frame, instance, v);
        vertices[lane].uv = v.uv;
        vertices[lane].id = uint2(payload.instance, meshletIndex << kTriangleBits);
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
