// SPDX-License-Identifier: Apache-2.0
// shaftMapMain: the maps of the light shafts (common/light_shafts.slang). Per texel, how much light passes the
// map's plane there, and how far it goes until an opaque surface stops it. Glass on the way tints what is
// behind its first surface.

import "kagami/shader_lib/passes.slang";
import "kagami/shader_lib/scene.slang";
import "common/fog.slang";
import "common/geometry.slang";
import "common/light_shafts.slang";
import "common/mirror_lights.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<ShaftMapParams> gParams;

[shader("compute")]
[numthreads(8, 8, 1)]
void shaftMapMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    ShaftMap map = shaftMap(frame, gParams.firstMap + id.z);
    float2 uv = (float2(id.xy) + 0.5) / float(map.size);
    float3 p = map.origin + map.u * uv.x + map.v * uv.y;
    ShaftTexel texel;
    texel.depth = 0.0;
    texel.glassDepth = 1e30;
    texel.light = 0;
    texel.tint = 0;
    float3 light;
    if (map.mirrorLight == kNoMirrorLight)
    {
        light = shadowTransmittance(frame, p, -map.direction, 1e30);
    }
    else
    {
        // From just in front of the mirror back over it.
        const float kBefore = 1e-3;
        float distance;
        float total;
        float3 front = p + map.direction * kBefore;
        bool reached = reachesMirrorLight(frame, frame.mirrorLights[map.mirrorLight], front, -map.direction, 1e-4,
                                          distance, total);
        light = reached ? shadowTransmittance(frame, front, -map.direction, distance * 0.999, map.mirrorLight)
                        : float3(0.0);
        p = offsetRayOrigin(p, map.normal);
    }
    if (any(light > 0.0))
    {
        texel.light = packShaftLight(light);
        RayDesc ray;
        ray.Origin = p;
        ray.Direction = map.direction;
        ray.TMin = 0.0;
        ray.TMax = 1e30;
        TraceHit hit;
        texel.depth = traceClosest(frame, ray, kTlasMaskOpaque, 0.0, hit) ? hit.distance : 1e30;
        if ((frame.flags & kFrameTransmissive) != 0)
        {
            ray.TMax = texel.depth;
            if (traceClosest(frame, ray, kTlasMaskTransmissive, 0.0, hit))
            {
                float end = min(texel.depth, 1e4) * 0.999;
                uint blocker;
                float blockerDistance;
                float3 tint = segmentTransmittance(frame, p, map.direction, end, blocker, blockerDistance) /
                              max(fogTransmittance(frame, p, map.direction, end), 1e-6);
                texel.glassDepth = hit.distance;
                texel.tint = packShaftLight(tint);
            }
        }
    }
    gParams.texels[map.first + id.y * map.size + id.x] = texel;
}
