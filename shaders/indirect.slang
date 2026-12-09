// SPDX-License-Identifier: Apache-2.0
// One-bounce diffuse GI (Charter §10.2, Mirror-0 subset): one cosine-distributed RayQuery per
// pixel. The result is the incident radiance estimate (demodulated: the accumulation pass
// multiplies by the diffuse albedo). On a hit it is the hit point's direct lighting; on a miss,
// the uniform environment. Emitters and the physical sky reached by the first bounce belong to
// ReSTIR DI (docs/rendering.md §4.1); with direct lighting off, the hit's emission and the
// environment are added instead (light proxies excepted).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/atmosphere.slang";
import "common/gbuffer.slang";
import "common/geometry.slang";
import "common/lighting.slang";
import "common/material.slang";
import "common/random.slang";
import "common/sampling.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<IndirectParams> gParams;

// Mip level for textures at indirect hits: one-bounce diffuse needs no texel detail.
static const float kHitTextureLod = 2.0;

[shader("compute")]
[numthreads(8, 8, 1)]
void indirectMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    GBufferPixel g = loadGBuffer(gParams.gbuffer, id.xy);
    if (!g.valid || (frame.flags & kFrameIndirectLighting) == 0)
    {
        gStorageTextures[gParams.incident][id.xy] = float4(0.0);
        return;
    }
    Random random = Random(id.xy, frame.frameIndex, 1);
    float3 direction = sampleCosineHemisphere(g.material.normal, random.next2());
    // Shading normals of tessellated surfaces send some samples below the geometric surface;
    // mirror them across it instead of dropping them, which would darken curved surfaces.
    float below = dot(direction, g.geometricNormal);
    if (below <= 0.0)
    {
        direction = normalize(direction - 2.0 * below * g.geometricNormal + 1e-4 * g.geometricNormal);
    }

    RayDesc ray;
    ray.Origin = offsetRayOrigin(g.position, g.geometricNormal);
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = 1e30;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> query;
    query.TraceRayInline(gAccelerationStructures[NonUniformResourceIndex(frame.tlas)], RAY_FLAG_NONE, 0xFF, ray);
    while (query.Proceed())
    {
    }

    // ReSTIR DI owns every emitter it samples, sun and physical sky included (docs/rendering.md
    // §4.1), so with lights on the first hit adds no emission and a miss adds only the uniform
    // environment, which DI does not sample.
    bool lightsOn = (frame.flags & kFrameDirectLighting) != 0;
    float3 incident = lightsOn && frame.skyProbability > 0.0 ? float3(0.0) : environmentRadiance(frame, direction);
    if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        uint instance = query.CommittedInstanceID();
        float2 b = query.CommittedTriangleBarycentrics();
        MeshRecord mesh = frame.meshes[frame.instances[instance].mesh];
        uint3 indices = primitiveIndices(mesh, query.CommittedPrimitiveIndex());
        Surface s = interpolateSurface(frame, instance, indices, float3(1.0 - b.x - b.y, b.x, b.y), direction);
        MaterialSample m = evaluateMaterial(frame, s, kHitTextureLod);
        incident = lightsOn || (s.flags & kInstanceLightProxy) != 0 ? float3(0.0) : m.emission;
        if (lightsOn)
        {
            incident += directLighting(frame, s.position, s.geometricNormal, -direction, m, random);
        }
    }
    gStorageTextures[gParams.incident][id.xy] = float4(incident, 1.0);
}
