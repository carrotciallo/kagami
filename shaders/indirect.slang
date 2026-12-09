// SPDX-License-Identifier: Apache-2.0
// One-bounce diffuse GI (Charter §10.2, Mirror-0 subset): one cosine-distributed RayQuery per
// pixel. The result is the incident radiance estimate (demodulated: the accumulation pass
// multiplies by the diffuse albedo). On a hit it is the hit point's direct lighting plus its
// emission, except for light proxies whose emission the direct pass already samples (so
// emission is never counted twice) and MIS-weighted for emissive triangles the direct pass
// samples too; on a miss it is the environment, MIS-weighted when the direct pass samples the sky.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/atmosphere.slang";
import "common/gbuffer.slang";
import "common/emitters.slang";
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

    bool lightsOn = (frame.flags & kFrameDirectLighting) != 0;
    float cosinePdf = max(dot(g.material.normal, direction), 0.0) / kPi;
    float3 incident = environmentRadiance(frame, direction);
    if (lightsOn)
    {
        incident *= powerHeuristic(cosinePdf, skyHitPdf(frame, direction));
    }
    if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        uint instance = query.CommittedInstanceID();
        float2 b = query.CommittedTriangleBarycentrics();
        MeshRecord mesh = frame.meshes[frame.instances[instance].mesh];
        uint3 indices = primitiveIndices(mesh, query.CommittedPrimitiveIndex());
        Surface s = interpolateSurface(frame, instance, indices, float3(1.0 - b.x - b.y, b.x, b.y), direction);
        MaterialSample m = evaluateMaterial(frame, s, kHitTextureLod);
        incident = (s.flags & kInstanceLightProxy) != 0 ? float3(0.0) : m.emission;
        if (lightsOn && isEmitterInstance(frame, instance))
        {
            // The direct pass samples this triangle too: weight the two strategies (MIS).
            float emitterPdf = emissiveHitPdf(frame, instance, query.CommittedPrimitiveIndex(), g.position, s.position);
            incident = surfaceEmission(frame, s, m) * powerHeuristic(cosinePdf, emitterPdf);
        }
        if (lightsOn)
        {
            incident += directLighting(frame, s.position, s.geometricNormal, -direction, m, false, random);
        }
    }
    gStorageTextures[gParams.incident][id.xy] = float4(incident, 1.0);
}
