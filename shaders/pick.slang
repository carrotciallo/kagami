// SPDX-License-Identifier: Apache-2.0
// Pick by ray (Charter §21.2, docs/rendering.md §7.1): an unjittered primary ray through the
// centre of one native pixel, so the hit matches the upscaled image and is independent of the
// VisBuffer. Entity, material and the exact camera-relative hit position; the CPU adds the camera
// origin in double precision. Cut-out texels are skipped, so a pick passes through them.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<PickParams> gParams;

[shader("compute")]
[numthreads(1, 1, 1)]
void pickMain()
{
    FrameConstants* frame = gParams.frame;
    // The native pixel centre in internal pixels; the jittered inverse projection adds the jitter.
    float2 internal = (float2(gParams.pixel) + 0.5) * float2(frame.extent) / float2(frame.nativeExtent);
    RayDesc ray;
    ray.Origin = cameraRayOrigin(frame, internal - frame.jitter);
    ray.Direction = cameraRay(frame, internal - frame.jitter);
    ray.TMin = 0.0;
    ray.TMax = 1e30;
    PickResult result = (PickResult)0;
    TraceHit hit;
    if (traceClosest(frame, ray, kTlasMaskCamera, 0.0, hit))
    {
        result.hit = 1;
        result.instance = hit.instance;
        result.entity = frame.instances[hit.instance].entity;
        result.material = frame.instances[hit.instance].material;
        result.position = ray.Origin + ray.Direction * hit.distance;
    }
    *gParams.result = result;
}
