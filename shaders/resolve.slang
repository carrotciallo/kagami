// SPDX-License-Identifier: Apache-2.0
// Compute material resolve over the Visibility Buffer (Charter §9.1): reconstructs the surface of
// each pixel analytically from its triangle, evaluates the material, and writes the G-buffer. It
// also writes the demodulation factors and the pre-exposed emission (or, for empty pixels, the
// environment and any sun disk), and clears the lighting signals (docs/rendering.md §6.1).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/environment.slang";
import "common/flat_mirror.slang";
import "common/gbuffer.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/material.slang";
import "common/opaque_surface.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<ResolveParams> gParams;

void writeSignals(uint2 pixel, float3 diffuseAlbedo, float4 specularAlbedo, float3 emission)
{
    SignalSlots s = gParams.signals;
    gStorageTextures[s.specular][pixel] = float4(0.0);
    gStorageTextures[s.direct][pixel] = float4(0.0);
    gStorageTextures[s.diffuseAlbedo][pixel] = float4(diffuseAlbedo, 1.0);
    gStorageTextures[s.specularAlbedo][pixel] = specularAlbedo;
    gStorageTextures[s.emission][pixel] = float4(emission, 0.0);
}

// The G-buffer but for lodOffset, and the albedos and emission of the signals. `v`: to the camera.
void writeSurface(FrameConstants* frame, uint2 pixel, float3 position, float3 geometric, MaterialSample m, float3 v)
{
    GBufferSlots g = gParams.gbuffer;
    gStorageTextures[g.position][pixel] = float4(position, viewDistance(frame, position));
    gStorageTextures[g.normal][pixel] = float4(m.normal, specularGuideRoughness(m));
    gStorageTextures[g.geometric][pixel] = float4(geometric, m.metallic);
    gStorageTextures[g.albedo][pixel] = float4(m.baseColor, m.specular);
    BsdfLobes lobes = decompose(frame.bsdfLuts, m, v, false);
    float nv = dot(m.normal, v);
    float3 specular = max(specularAlbedo(lobes, nv), float3(1e-3));
    writeSignals(pixel, max(diffuseAlbedo(lobes), float3(1e-3)), float4(specular, indirectShare(lobes, nv, specular)),
                 m.emission * frame.exposure);
}

// Roughness written to the G-buffer as the specular guide of the network. The specular signal of a
// coated material holds the coat's sharp reflection on top of the base lobe, so the guide takes the
// smoother of the two; it stays out of the mirror class unless the base is a mirror.
// loadGBuffer evaluates coated (extended) materials again, so lighting keeps the base roughness.
float specularGuideRoughness(MaterialSample m)
{
    if (m.clearcoat <= 0.0 || m.roughness < kMirrorRoughness)
    {
        return m.roughness;
    }
    return max(min(m.roughness, m.clearcoatRoughness), kMirrorRoughness);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void resolveMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    gStorageTexturesUint[gParams.gbuffer.mirror][id.xy] = uint4(0);
    uint2 vis = gStorageTexturesUint[gParams.visibility][id.xy].xy;
    if (vis.x == kInvalidInstance)
    {
        gStorageTextures[gParams.motion][id.xy] = float4(0.0);
        gStorageTextures[gParams.reactive][id.xy] = float4(0.0);
        gStorageTextures[gParams.gbuffer.position][id.xy] = float4(0.0);
        gStorageTextures[gParams.gbuffer.normal][id.xy] = float4(0.0);
        gStorageTextures[gParams.gbuffer.geometric][id.xy] = float4(0.0);
        gStorageTextures[gParams.gbuffer.albedo][id.xy] = float4(0.0);
        gStorageTextures[gParams.gbuffer.lodOffset][id.xy] = float4(0.0);
        float3 d = cameraRay(frame, float2(id.xy) + 0.5);
        float3 background = environmentRadiance(frame, d) + directionalDisks(frame, d);
        writeSignals(id.xy, float3(0.0), float4(0.0), background * frame.exposure);
        return;
    }
    Surface s = visBufferSurface(frame, vis, id.xy);
    s.uvDdx *= exp2(gParams.textureLod); // sampleTexture() takes these where it can.
    s.uvDdy *= exp2(gParams.textureLod);
    gStorageTextures[gParams.motion][id.xy] = float4(analyticMotion(frame, vis, id.xy, s), 0.0);
    MaterialSample m = evaluateMaterial(frame, s, gParams.textureLod);
    gStorageTextures[gParams.reactive][id.xy] = float4(turnedReflection(frame, id.xy, s.position, m), 0.0, 0.0, 0.0);
    writeTextureFeedback(frame, gParams.feedback, s, id.xy);
    float3 v = directionToViewer(frame, s.position);
    if (dot(m.normal, v) <= kBsdfMinCos)
    {
        // A normal map tilted away from a grazing viewer leaves no lobe facing the camera, so every
        // real-time signal would come out zero; shade with the facet, as reference_pt and path
        // vertices do (#216).
        m.normal = s.geometricNormal;
    }
    // docs/geometry.md §4.4: the raster cluster and the BLAS LOD the instance's rays hit each lie
    // near their error from the LOD0 surface, possibly on opposite sides. meshoptimizer derives
    // both errors from area-weighted quadrics, which fall short of the farthest point: on the B3
    // test sphere 1.5x the cluster error was the least that kept its sunlit side free of
    // self-shadow.
    static const float kLodOffsetScale = 2.0;
    InstanceRecord instance = frame.instances[vis.x];
    MeshRecord mesh = frame.meshes[instance.mesh];
    // A negative error marks a cluster the streaming clamp always draws (ClusterLod).
    float clusterError = mesh.clusterLods == nullptr ? 0.0 : abs(mesh.clusterLods[vis.y >> kTriangleBits].error);
    // The facets of a simplified cluster tilt away from the surface they stand for, slivers by up to
    // 90 degrees, and one that faces away from a light would turn black inside the lit side (#289).
    // The interpolated vertex normal follows that surface, so it is the better geometric normal.
    float3 geometric = clusterError > 0.0 && dot(s.normal, v) > 0.0 ? s.normal : s.geometricNormal;
    writeSurface(frame, id.xy, s.position, geometric, m, v);
    float lodOffset = kLodOffsetScale * (clusterError + mesh.blasErrors[instance.blasLod]) *
                      maxScale(instance.objectToWorld);
    gStorageTextures[gParams.gbuffer.lodOffset][id.xy] = float4(lodOffset, 0.0, 0.0, 0.0);
}

// After resolveMain: what flat mirrors show in place of their own surface (common/flat_mirror.slang).
[shader("compute")]
[numthreads(8, 8, 1)]
void resolveMirrorsMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent) || gStorageTextures[gParams.gbuffer.position][pixel].w <= 0.0 ||
        gStorageTextures[gParams.gbuffer.normal][pixel].w >= kMirrorRoughness ||
        gStorageTextures[gParams.gbuffer.geometric][pixel].w < 1.0)
    {
        return;
    }
    uint2 vis = gStorageTexturesUint[gParams.visibility][pixel].xy;
    Surface s = visBufferSurface(frame, vis, pixel);
    MaterialSample m = evaluateMaterial(frame, s, gParams.textureLod);
    MirrorImage image;
    if (!flatMirror(s, m) || !mirrorImage(frame, pixel, vis.x, s, m, gParams.textureLod, image))
    {
        return;
    }
    if (image.found)
    {
        writeTextureFeedback(frame, gParams.feedback, image.seen, pixel);
    }
    writeSurface(frame, pixel, image.position, image.geometric, image.material, directionToViewer(frame, image.position));
    gStorageTextures[gParams.gbuffer.lodOffset][pixel] = float4(-1.0);
    gStorageTexturesUint[gParams.gbuffer.mirror][pixel] = packMirror(image.mirror);
    gStorageTextures[gParams.motion][pixel] = float4(image.motion, 0.0);
}
