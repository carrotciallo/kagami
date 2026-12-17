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
    uint count = (mesh.meshletCount + kTaskMeshlets - 1) / kTaskMeshlets;
    uint first;
    InterlockedAdd(gParams.slots[gParams.slotOffset + item.slot].groupCountX, count, first);
    uint base = gParams.taskOffset + item.taskBase + first;
    for (uint i = 0; i < count; ++i)
    {
        TaskItem task;
        task.instance = item.instance;
        task.meshletBase = i * kTaskMeshlets;
        task.visibility = item.visibility + 1 + i;
        task.drawn = drawn;
        frame.tasks[base + i] = task;
    }
}
