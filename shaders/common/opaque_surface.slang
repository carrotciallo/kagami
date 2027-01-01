// SPDX-License-Identifier: Apache-2.0
// What the material resolves of the internal and of the native pixels share (docs/rendering.md §6.1, §7.6).

import "kagami/shader_lib/scene.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/material.slang";

// How much of the specular albedo belongs to lobes that gi_trace lights.
float indirectShare(BsdfLobes lobes, float nv, float3 albedo)
{
    BsdfLobes b = lobesOfGi(lobes);
    float3 rough = b.baseSpecularOn * baseSpecularAlbedo(b, nv) + b.coatOn * coatAlbedo(b) + sheenAlbedo(b, nv);
    return saturate(luminance(rough) / luminance(albedo));
}

// reprojectedMotion() of the surface at `pixel` (docs/rendering.md §7.1), from
// the same ray barycentrics as visBufferSurface. The rasterizer interpolates the previous clip
// position across the triangle, which on the 1000 m gallery floor was off by up to 0.4 px on a
// still camera: a history was then resampled by that much every frame, which
// blurred static shadow edges over several pixels.
float3 analyticMotion(FrameConstants* frame, uint2 vis, uint2 pixel, Surface s)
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
    float3 current = isfinite(t) ? origin + direction * t : s.position;
    float3 previous = current;
    // Exactly zero for a still object.
    if (hasMoved(instance, mesh))
    {
        float3 w = rayBarycentrics(origin, direction, p0,
                                   transformPoint(instance.objectToWorld, mesh.vertices[indices.y].position),
                                   transformPoint(instance.objectToWorld, mesh.vertices[indices.z].position));
        previous += pointDisplacement(instance, mesh, indices, w);
    }
    return reprojectedMotion(frame, pixel, current, previous);
}

// How far, in pixels up to 1, moving waves have moved what a smooth surface reflects since the previous
// frame (docs/rendering.md §9.7). A rough lobe averages the waves anyway, and needs its history.
float turnedReflection(FrameConstants* frame, uint2 pixel, float3 position, MaterialSample m)
{
    float pixels = 2.0 * m.waveTurn * footprintDistance(frame, position) / pixelSizeAt(frame, float2(pixel), position);
    return saturate(pixels) * (1.0 - smoothstep(kMirrorRoughness, 0.3, m.roughness));
}
