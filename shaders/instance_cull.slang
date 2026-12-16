// SPDX-License-Identifier: Apache-2.0
// GPU instance culling (docs/geometry.md §4.1), one thread per CullItem: an instance whose
// bounding sphere lies outside one of the five frustum planes is dropped; a visible one appends
// task items for all of its meshlets, kTaskMeshlets per item, to its draw slot with one atomic.
// The slot's group count is the indirect mesh draw's (frame.cpp visbuffer, translucent.cpp).
// Item order inside a slot follows the atomics; the task shader still culls each meshlet.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";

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
    CullItem item = gParams.items[id.x];
    InstanceRecord instance = frame.instances[item.instance];
    MeshRecord mesh = frame.meshes[instance.mesh];
    float3x4 m = instance.objectToWorld;
    if (!sphereInFrustum(frame, transformPoint(m, mesh.boundsCenter), mesh.boundsRadius * maxScale(m)))
    {
        return;
    }
    uint count = (mesh.meshletCount + kTaskMeshlets - 1) / kTaskMeshlets;
    uint first;
    InterlockedAdd(gParams.slots[item.slot].groupCountX, count, first);
    for (uint i = 0; i < count; ++i)
    {
        TaskItem task;
        task.instance = item.instance;
        task.meshletBase = i * kTaskMeshlets;
        frame.tasks[item.taskBase + first + i] = task;
    }
}
