// SPDX-License-Identifier: Apache-2.0
// Compute material resolve over the Visibility Buffer (Charter §9.1): reconstructs the surface of
// each pixel analytically from its triangle, evaluates the material, and writes the G-buffer. It
// also writes the demodulation factors and the pre-exposed emission (or, for empty pixels, the
// environment and any sun disk), and clears the two lighting signals (docs/rendering.md §6.1).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/environment.slang";
import "common/bsdf.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/material.slang";
import "kagami/shader_lib/passes.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<ResolveParams> gParams;

void writeSignals(uint2 pixel, float3 diffuseAlbedo, float3 specularAlbedo, float3 emission)
{
    SignalSlots s = gParams.signals;
    if (s.diffuse != kNoSignal) // Else the lighting grid has them.
    {
        gStorageTextures[s.diffuse][pixel] = float4(0.0, 0.0, 0.0, kMaxHitDistance);
        gStorageTextures[s.specular][pixel] = float4(0.0, 0.0, 0.0, kMaxHitDistance);
        gStorageTextures[s.direct][pixel] = float4(0.0);
        if (s.direction != kNoSignal)
        {
            gStorageTextures[s.direction][pixel] = float4(0.0);
        }
    }
    gStorageTextures[s.diffuseAlbedo][pixel] = float4(diffuseAlbedo, 1.0);
    gStorageTextures[s.specularAlbedo][pixel] = float4(specularAlbedo, 1.0);
    if (s.emission != kNoSignal) // Else this is the lighting grid.
    {
        gStorageTextures[s.emission][pixel] = float4(emission, 0.0);
    }
}

// Roughness written to the G-buffer as the specular guide of the denoiser and of ray
// reconstruction. The specular signal of a coated material holds the coat's sharp reflection on top
// of the base lobe, so the guide takes the smoother of the two; it stays out of the mirror class
// unless the base is a mirror, because the base lobe's noise still needs the glossy filters.
// loadGBuffer evaluates coated (extended) materials again, so lighting keeps the base roughness.
float specularGuideRoughness(MaterialSample m)
{
    if (m.clearcoat <= 0.0 || m.roughness < kMirrorRoughness)
    {
        return m.roughness;
    }
    return max(min(m.roughness, m.clearcoatRoughness), kMirrorRoughness);
}

// Previous minus current pixel position of the surface at `pixel` (docs/rendering.md §7.1), from
// the same ray barycentrics as visBufferSurface. The rasterizer interpolates the previous clip
// position across the triangle, which on the 1000 m gallery floor was off by up to 0.4 px on a
// still camera: dn_temporal then resampled its history by that much every frame and blurred
// static shadow edges over several pixels.
float2 analyticMotion(FrameConstants* frame, uint2 vis, uint2 pixel, Surface s)
{
    InstanceRecord instance = frame.instances[vis.x];
    MeshRecord mesh = frame.meshes[instance.mesh];
    uint3 indices = meshletTriangleIndices(mesh, vis.y >> kTriangleBits, vis.y & ((1u << kTriangleBits) - 1u));
    float3 o0 = mesh.vertices[indices.x].position;
    float3 p0 = transformPoint(instance.objectToWorld, o0);
    float2 center = float2(pixel) + 0.5;
    float3 origin = cameraRayOrigin(frame, center);
    float3 direction = cameraRay(frame, center);
    // The ray-plane distance stays exact for vertices far from the camera, where interpolating
    // them by barycentrics (s.position) cancels.
    float t = dot(p0 - origin, s.geometricNormal) / dot(direction, s.geometricNormal);
    float3 previous = isfinite(t) ? origin + direction * t : s.position;
    // Exactly zero for a still object.
    if (hasMoved(instance, mesh))
    {
        float3 w = rayBarycentrics(origin, direction, p0,
                                   transformPoint(instance.objectToWorld, mesh.vertices[indices.y].position),
                                   transformPoint(instance.objectToWorld, mesh.vertices[indices.z].position));
        previous += pointDisplacement(instance, mesh, indices, w);
    }
    float4 prevClip = mul(frame.prevViewProjection, float4(previous, 1.0));
    if (prevClip.w <= 0.0)
    {
        // Behind the previous camera: out of bounds, as visbuffer.slang does.
        return -center - float2(1.0);
    }
    float2 prevPixel = (prevClip.xy / prevClip.w * 0.5 + 0.5) * float2(frame.extent);
    return prevPixel - (center + frame.jitter);
}

// How far, in pixels up to 1, moving waves have moved what a smooth surface reflects since the previous
// frame (docs/rendering.md §9.7). A rough lobe averages the waves anyway, and needs its history.
float turnedReflection(FrameConstants* frame, uint2 pixel, float3 position, MaterialSample m)
{
    float pixels = 2.0 * m.waveTurn * footprintDistance(frame, position) / pixelSizeAt(frame, float2(pixel), position);
    return saturate(pixels) * (1.0 - smoothstep(kMirrorRoughness, 0.3, m.roughness));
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
    uint2 vis = gStorageTexturesUint[gParams.visibility][id.xy].xy;
    if (vis.x == kInvalidInstance)
    {
        gStorageTextures[gParams.motion][id.xy] = float4(0.0);
        gStorageTextures[gParams.reactive][id.xy] = float4(0.0);
        gStorageTextures[gParams.gbuffer.position][id.xy] = float4(0.0);
        gStorageTextures[gParams.gbuffer.normal][id.xy] = float4(0.0);
        if (gParams.gbuffer.geometric != kNoSignal)
        {
            gStorageTextures[gParams.gbuffer.geometric][id.xy] = float4(0.0);
            gStorageTextures[gParams.gbuffer.albedo][id.xy] = float4(0.0);
            gStorageTextures[gParams.gbuffer.lodOffset][id.xy] = float4(0.0);
        }
        float3 d = cameraRay(frame, float2(id.xy) + 0.5);
        float3 background = environmentRadiance(frame, d) + directionalDisks(frame, d);
        writeSignals(id.xy, float3(1.0), float3(1.0), background * frame.exposure);
        return;
    }
    Surface s = visBufferSurface(frame, vis, id.xy);
    if ((frame.flags & kFrameReconstructed) != 0)
    {
        s.uvDdx *= exp2(gParams.textureLod); // sampleTexture() takes these where it can.
        s.uvDdy *= exp2(gParams.textureLod);
    }
    gStorageTextures[gParams.motion][id.xy] = float4(analyticMotion(frame, vis, id.xy, s), 0.0, 0.0);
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
    gStorageTextures[gParams.gbuffer.position][id.xy] = float4(s.position, viewDistance(frame, s.position));
    gStorageTextures[gParams.gbuffer.normal][id.xy] = float4(m.normal, specularGuideRoughness(m));
    BsdfLobes lobes = decompose(frame.bsdfLuts, m, v, false);
    writeSignals(id.xy, max(diffuseAlbedo(lobes), float3(1e-3)), max(specularAlbedo(lobes, dot(m.normal, v)), float3(1e-3)),
                 m.emission * frame.exposure);
    if (gParams.gbuffer.geometric == kNoSignal)
    {
        return; // What only lighting reads is written for the lighting grid.
    }
    gStorageTextures[gParams.gbuffer.albedo][id.xy] = float4(m.baseColor, m.specular);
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
    gStorageTextures[gParams.gbuffer.geometric][id.xy] = float4(geometric, m.metallic);
    float lodOffset = kLodOffsetScale * (clusterError + mesh.blasErrors[instance.blasLod]) *
                      maxScale(instance.objectToWorld);
    gStorageTextures[gParams.gbuffer.lodOffset][id.xy] = float4(lodOffset, 0.0, 0.0, 0.0);
}
