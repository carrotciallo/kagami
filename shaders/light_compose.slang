// SPDX-License-Identifier: Apache-2.0
// light_compose (docs/rendering.md §6.1): the light of a pixel times its albedo, plus emission, aerial
// perspective and fog, with the share that those let through in a. The result is still as noisy as the rays left it.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/atmosphere.slang";
import "common/fog.slang";
import "common/gbuffer.slang";
import "common/geometry.slang";
import "common/light_shafts.slang";
import "common/pixel_pick.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<LightComposeParams> gParams;

// The pixels of a group share the nearest hit of the light rays around it.
groupshared uint gNearest;
static const int kNearestStep = 3; // Pixels between the 8 x 8 rays that it is the least of.

[shader("compute")]
[numthreads(8, 8, 1)]
void lightComposeMain(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID)
{
    LightComposeParams p = gParams;
    FrameConstants* frame = p.frame;
    uint2 pixel = id.xy;
    int2 corner = int2(pixel - local.xy);
    if (all(local.xy == 0))
    {
        gNearest = asuint(kSkyDistance);
    }
    GroupMemoryBarrierWithGroupSync();
    // Positive floats are in the order of their bits.
    InterlockedMin(gNearest,
                   asuint(nearestHit(frame, p.blockLights, corner + 4 + (2 * int2(local.xy) - 7) * kNearestStep / 2)));
    GroupMemoryBarrierWithGroupSync();
    if (any(pixel >= frame.extent))
    {
        return;
    }
    float3 indirect = frame.exposure * gatherBlockLight(frame, p.gbuffer, p.blockLights, pixel, asfloat(gNearest));
    float4 radiance = float4(remodulate(p.signals, pixel, indirect, frame.exposure) *
                                 mirrorShare(p.gbuffer.mirror, pixel),
                             1.0);
    float2 center = float2(pixel) + 0.5;
    float2 uv = center / float2(frame.extent);
    float3 direction = cameraRay(frame, center);
    float distance = gStorageTextures[p.gbuffer.position][pixel].w;
    if (distance <= 0.0)
    {
        distance = kSkyDistance;
    }
    else if ((frame.flags & kFrameAtmosphere) != 0 && distance < kSkyInMirror)
    {
        radiance = applyAerialPerspective(frame.sky, uv, distance, radiance.rgb);
    }
    float through = radiance.a;
    radiance = applyFroxelFog(frame, uv, direction, distance, radiance.rgb);
    radiance.a *= through;
    if ((frame.flags & kFrameLightShafts) != 0)
    {
        // Longer steps where the frames after this one average their noise.
        float step = any(frame.jitter != 0.0) ? 2.0 * kShaftStep : kShaftStep;
        radiance.rgb += lightShafts(frame, p.shafts, cameraRayOrigin(frame, center), direction, distance, step,
                                shaftOffset(frame, pixel));
    }
    gStorageTextures[p.radiance][pixel] = radiance;
}
