// SPDX-License-Identifier: Apache-2.0
// GPU instance culling (docs/geometry.md §4.1, §4.2), one thread per CullItem: an instance whose
// bounding sphere lies outside one of the five frustum planes is dropped; a visible one appends
// task items for all of its meshlets, kTaskMeshlets per item, to its draw slot with one atomic.
// The slot's group count is the indirect mesh draw's (frame.cpp visbuffer, translucent.cpp).
// Item order inside a slot follows the atomics; the task shader still culls each meshlet.
//
// Two-phase occlusion: phase 1 keeps only instances whose visibility word is set from last
// frame. Phase 2 tests every instance against the Hi-Z, rewrites its word, and appends the
// visible ones with `drawn` telling the task shader whether phase 1 drew them. Items with
// kNoVisibility (the translucent prepass) are culled against the frustum only, in phase 1.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";
import "common/occlusion.slang";

[[vk::push_constant]] ConstantBuffer<InstanceCullParams> gParams;

// Meshlets [x, y) whose level can pass the task shader's cluster LOD test (docs/geometry.md §4.1,
// §4.3) somewhere on the instance: a level is kept when its smallest error can be acceptable at
// the instance's farthest distance and its largest parent error unacceptable at the nearest.
// lodScale 0 keeps level 0.
uint2 lodRange(FrameConstants* frame, MeshRecord mesh, float3x4 m, float3 center, float lodScale)
{
    if (mesh.lodLevels == nullptr)
    {
        return uint2(0, mesh.meshletCount);
    }
    if (lodScale == 0.0)
    {
        return uint2(0, mesh.level0Meshlets);
    }
    float scale = maxScale(m);
    float zNear = -frame.frustumPlanes[4].w;
    float distance = length(center);
    float reach = mesh.lodRadius * scale;
    float farthest = orthographic(frame) ? frame.orthographicDistance : max(distance + reach, zNear);
    float nearest = orthographic(frame) ? frame.orthographicDistance : max(distance - reach, zNear);
    float k = lodScale * scale;
    uint2 range = uint2(mesh.meshletCount, 0);
    for (uint i = 0; i < mesh.lodLevelCount; ++i)
    {
        LodLevel level = mesh.lodLevels[i];
        if (level.minError * k <= farthest && level.maxParentError * k > nearest)
        {
            range = uint2(min(range.x, level.first), max(range.y, level.first + level.count));
        }
    }
    return range;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void instanceCullMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gParams.itemCount)
    {
        return;
    }
    FrameConstants* frame = gParams.frame;
    OcclusionParams occlusion = gParams.occlusion;
    CullItem item = gParams.items[id.x];
    bool tracked = occlusion.phase != kCullFrustum && item.visibility != kNoVisibility;
    uint drawn = 0;
    if (tracked)
    {
        drawn = occlusion.visibility[item.visibility];
        if (occlusion.phase == kCullPhase1 && drawn == 0)
        {
            return;
        }
    }
    InstanceRecord instance = frame.instances[item.instance];
    MeshRecord mesh = frame.meshes[instance.mesh];
    float3x4 m = instance.objectToWorld;
    float3 center = transformPoint(m, mesh.boundsCenter);
    float radius = mesh.boundsRadius * maxScale(m);
    bool visible = sphereInFrustum(frame, center, radius);
    if (tracked && occlusion.phase == kCullPhase2)
    {
        visible = visible && !sphereOccluded(frame, occlusion, center, radius);
        occlusion.visibility[item.visibility] = visible ? 1u : 0u;
    }
    if (!visible)
    {
        return;
    }
    uint2 range = lodRange(frame, mesh, m, center, item.visibility == kNoVisibility ? 0.0 : gParams.lodScale);
    // Task items start at a multiple of kTaskMeshlets, so each covers one visibility word.
    uint firstItem = range.x / kTaskMeshlets;
    uint count = range.y > range.x ? (range.y + kTaskMeshlets - 1) / kTaskMeshlets - firstItem : 0;
    if (count == 0)
    {
        return;
    }
    uint first;
    InterlockedAdd(gParams.slots[gParams.slotOffset + item.slot].groupCountX, count, first);
    uint base = gParams.taskOffset + item.taskBase + first;
    for (uint i = 0; i < count; ++i)
    {
        TaskItem task;
        task.instance = item.instance;
        task.meshletBase = (firstItem + i) * kTaskMeshlets;
        task.visibility = item.visibility + 1 + firstItem + i;
        task.drawn = drawn;
        frame.tasks[base + i] = task;
    }
}
