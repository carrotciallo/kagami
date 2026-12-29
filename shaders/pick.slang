// SPDX-License-Identifier: Apache-2.0
// Pick by ray (Charter §21.2, docs/rendering.md §7.1): an unjittered primary ray through the
// centre of one native pixel, so the hit matches the upscaled image and is independent of the
// VisBuffer. Entity, material and the exact camera-relative hit position; the CPU adds the camera
// origin in double precision. Cut-out texels are skipped, so a pick passes through them.
//   pickVisBufferMain: Visibility-Buffer pick without tracing a ray (solid view, RFC 0006 §3.8).
//   probeMain:         1-pixel linear Rec.2020 radiance and CIE Y nit probe (ED5).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<PickParams> gParams;
[[vk::push_constant]] ConstantBuffer<ProbeParams> gProbe;

PickResult pickFromVisBuffer(FrameConstants* frame, uint visibilitySlot, uint2 nativePixel)
{
    PickResult result = (PickResult)0;
    uint2 internal = min(
        uint2((float2(nativePixel) + 0.5) * float2(frame.extent) / float2(frame.nativeExtent)),
        frame.extent - 1);
    uint2 vis = gStorageTexturesUint[visibilitySlot][internal].xy;
    if (vis.x != kInvalidInstance)
    {
        Surface s = visBufferSurface(frame, vis, internal);
        result.hit = 1;
        result.instance = vis.x;
        result.entity = s.entity;
        result.material = s.material;
        result.position = s.position;
    }
    return result;
}

[shader("compute")]
[numthreads(1, 1, 1)]
void pickMain()
{
    FrameConstants* frame = gParams.frame;
    if (gParams.useVisBuffer != 0)
    {
        *gParams.result = pickFromVisBuffer(frame, gParams.visibility, gParams.pixel);
        return;
    }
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

[shader("compute")]
[numthreads(1, 1, 1)]
void pickVisBufferMain()
{
    *gParams.result = pickFromVisBuffer(gParams.frame, gParams.visibility, gParams.pixel);
}

[shader("compute")]
[numthreads(1, 1, 1)]
void probeMain()
{
    float3 rgb = gStorageTextures[gProbe.radiance][gProbe.pixel].rgb;
    ProbeResult result;
    result.radiance = rgb;
    result.luminance = luminance(rgb);
    *gProbe.result = result;
}
