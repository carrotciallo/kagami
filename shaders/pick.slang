// SPDX-License-Identifier: Apache-2.0
// Pick by ray (Charter §21.2, docs/rendering.md §7.1): an unjittered primary ray through the
// centre of one native pixel, so the hit matches the upscaled image and is independent of the
// VisBuffer. Entity, material and the exact camera-relative hit position; the CPU adds the camera
// origin in double precision.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";

[[vk::push_constant]] ConstantBuffer<PickParams> gParams;

[shader("compute")]
[numthreads(1, 1, 1)]
void pickMain()
{
    FrameConstants* frame = gParams.frame;
    // The native pixel centre in internal pixels; the jittered inverse projection adds the jitter.
    float2 internal = (float2(gParams.pixel) + 0.5) * float2(frame.extent) / float2(frame.nativeExtent);
    RayDesc ray;
    ray.Origin = float3(0.0);
    ray.Direction = cameraRay(frame, internal - frame.jitter);
    ray.TMin = 0.0;
    ray.TMax = 1e30;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
    query.TraceRayInline(gAccelerationStructures[NonUniformResourceIndex(frame.tlas)], RAY_FLAG_NONE, 0xFF, ray);
    while (query.Proceed())
    {
    }
    PickResult result = (PickResult)0;
    if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        uint instance = query.CommittedInstanceID();
        result.hit = 1;
        result.instance = instance;
        result.entity = frame.instances[instance].entity;
        result.material = frame.instances[instance].material;
        result.position = ray.Direction * query.CommittedRayT();
    }
    *gParams.result = result;
}
