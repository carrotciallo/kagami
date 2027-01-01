// SPDX-License-Identifier: Apache-2.0
// Meshlet culling (docs/geometry.md §4.1), one workgroup per TaskItem of a draw, dispatched with the
// counts of instance_cull: tests up to kTaskMeshlets meshlets of one instance against the view
// frustum and, for single-sided materials, their normal cones, and in the two-phase occlusion cull
// (§4.2) against last frame's visibility bits (phase 1) or the Hi-Z (phase 2, which rewrites the
// bits). The ones to draw join the draw's meshlet list, which the mesh shaders of visbuffer.slang read.
// A compute pass, not a task shader: those run on a second queue of AMD hardware that the driver
// pairs with the graphics queue for every submission, and the pair has stopped each other for good.

import "kagami/shader_lib/scene.slang";
import "common/geometry.slang";
import "common/material.slang";
import "common/occlusion.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<MeshletCullParams> gParams;

groupshared uint gVisibleCount;
groupshared uint gVisibleBits;
groupshared uint gFirst;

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

[shader("compute")]
[numthreads(kTaskMeshlets, 1, 1)]
void meshletCullMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    FrameConstants* frame = gParams.frame;
    uint task = gParams.taskBase + group.x;
    TaskItem item = frame.tasks[task];
    InstanceRecord instance = frame.instances[item.instance];
    MeshRecord mesh = frame.meshes[instance.mesh];
    bool doubleSided = (frame.materials[instance.material].flags & kMaterialDoubleSided) != 0;
    if (lane == 0)
    {
        gVisibleCount = 0;
        gVisibleBits = 0;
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
    uint place = 0;
    if (draw)
    {
        InterlockedAdd(gVisibleCount, 1u, place);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0)
    {
        if (phase == kCullPhase2)
        {
            gParams.occlusion.visibility[item.visibility] = gVisibleBits;
        }
        if (gVisibleCount != 0)
        {
            uint end;
            if (gParams.ordered != 0)
            {
                gFirst = group.x * kTaskMeshlets;
                end = gFirst + kTaskMeshlets;
                InterlockedMax(*gParams.length, end);
            }
            else
            {
                InterlockedAdd(*gParams.length, gVisibleCount, gFirst);
                end = min(gFirst + gVisibleCount, gParams.capacity);
            }
            InterlockedMax(gParams.slot->groupCountX, kMeshGroupRow);
            InterlockedMax(gParams.slot->groupCountY, (end + kMeshGroupRow - 1) / kMeshGroupRow);
            if (gParams.drawnMeshlets != nullptr)
            {
                InterlockedAdd(*gParams.drawnMeshlets, gVisibleCount);
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    uint entry = task * kTaskMeshlets + lane;
    if (gParams.ordered != 0)
    {
        gParams.meshlets[group.x * kTaskMeshlets + lane] = draw ? entry : kNoMeshlet;
    }
    else if (draw && gFirst + place < gParams.capacity)
    {
        gParams.meshlets[gFirst + place] = entry;
    }
}
