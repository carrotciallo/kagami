// SPDX-License-Identifier: Apache-2.0
// What a flat mirror shows (docs/rendering.md §5.3), for the internal and for the native pixels: the reflection has one
// direction, so one ray finds its surface, and that takes the place of the mirror. It then gets its light as if the
// camera saw it, with a texture that is as sharp.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/gbuffer.slang";
import "common/geometry.slang";
import "common/material.slang";
import "common/microfacet.slang";
import "common/path.slang";
import "common/random.slang";
import "common/toon_history.slang"; // HistorySurface
import "common/trace.slang";

static const float kFlatTurn = 1e-9;   // Most Surface::normalTurn of a flat mirror.
static const float kFlatCosine = 0.99999; // Between its normal maps, its vertices and its facet.
static const uint kMostPanes = 4; // Between the mirror and the surface that it shows.

bool flatMirror(Surface s, MaterialSample m)
{
    return m.metallic == 1.0 && m.roughness < kMirrorRoughness && m.clearcoat <= 0.0 && m.waveTurn == 0.0 &&
           s.normalTurn < kFlatTurn && dot(m.normal, s.geometricNormal) > kFlatCosine;
}

// A surface behind the mirror, where its image is.
struct MirrorImage
{
    MirrorPlane mirror;
    float3 position;
    float3 geometric;
    MaterialSample material; // Without the M6 lobes. Its emission holds the lamps before it, and what panes reflect.
    float3 motion;           // reprojectedMotion().
    Surface seen;            // In front of the mirror, where `found`.
    bool found;              // False: the sky.
};

static const float kLeastGlint = 0.02; // Of the light that a pane sends back.

// What the mirror `s` of material `m` shows at `pixel`; false where that is thick glass, which has no single surface.
bool mirrorImage(FrameConstants* frame, uint2 pixel, uint mirrorInstance, Surface s, MaterialSample m,
                 float textureLod, out MirrorImage image)
{
    image = (MirrorImage)0;
    float3 n = s.geometricNormal;
    float3 v = directionToViewer(frame, s.position);
    MirrorPlane plane = {n, dot(n, s.position),
                         baseSpecularAlbedo(decompose(frame.bsdfLuts, m, v, false), dot(n, v))};
    RayBundle rays = cameraRays(frame, pixel);
    for (int i = 0; i < 3; ++i)
    {
        rays.origin[i] = mirroredPoint(plane, rays.origin[i]);
        rays.direction[i] = reflect(rays.direction[i], n);
    }
    float3 direction = rays.direction[0];
    float3 origin = offsetRayOrigin(s.position, n);
    float3 shine = float3(0.0); // With plane.share.
    Random random = Random(pixel, frame.frameIndex, kRandomSpecTrace); // spec_trace leaves these pixels out.
    TraceHit hit;
    [loop]
    for (uint i = 0; i < kMostPanes; ++i)
    {
        image.found = traceClosest(frame, rayFrom(origin, direction), kRayMaskAll, 0.0, hit);
        PathVertex x = {};
        if (image.found)
        {
            InstanceRecord record = frame.instances[hit.instance];
            uint3 indices = primitiveIndices(frame.meshes[record.mesh], record.blasLod, hit.primitive);
            image.seen = surfaceOfRays(frame, hit.instance, indices, rays);
            image.seen.uvDdx *= exp2(textureLod);
            image.seen.uvDdy *= exp2(textureLod);
            image.material = evaluateMaterial(frame, image.seen, textureLod);
            x.distance = hit.distance;
            x.material.emission = image.material.emission;
            x.cacheable = image.seen.frontFace || (frame.materials[image.seen.material].flags & kMaterialDoubleSided) != 0;
            x.lightProxy = (image.seen.flags & kInstanceLightProxy) != 0;
        }
        shine += plane.share * mirrorEmission(frame, origin, direction, image.found, x, 0.0);
        if (!image.found || image.material.transmission <= 0.0)
        {
            break;
        }
        if (image.material.thickness > 0.0)
        {
            return false;
        }
        // Both faces of a pane reflect, each part of it once more.
        float f = fresnelDielectric(abs(dot(image.material.normal, direction)), image.material.ior);
        float glint = 2.0 * f / (1.0 + f);
        if (glint > kLeastGlint)
        {
            shine += plane.share * glint * reflectedByGlass(frame, image.seen.position, image.seen.geometricNormal, direction,
                                                            image.seen.vertexScale, 0.0, random);
        }
        plane.share *= image.material.baseColor * (image.material.transmission * (1.0 - f) / (1.0 + f));
        origin = offsetRayOrigin(image.seen.position, -image.seen.geometricNormal, image.seen.vertexScale);
    }
    plane.share = max(plane.share, float3(1e-4));
    image.mirror = plane;
    HistorySurface mirrorNow = {s.position, n, mirrorInstance};
    float3 position = s.position + direction * kFarImage;
    float3 before = position;
    if (image.found)
    {
        position = image.seen.position;
        InstanceRecord record = frame.instances[hit.instance];
        MeshRecord mesh = frame.meshes[record.mesh];
        before = position; // Exactly, for a still object.
        if (hasMoved(record, mesh))
        {
            float3 w = float3(1.0 - hit.barycentrics.x - hit.barycentrics.y, hit.barycentrics);
            before += pointDisplacement(record, mesh, primitiveIndices(mesh, record.blasLod, hit.primitive), w);
        }
        image.geometric = reflect(image.seen.geometricNormal, n);
        if (dot(image.material.normal, -direction) <= kBsdfMinCos)
        {
            image.material.normal = image.seen.geometricNormal;
        }
        image.material.normal = reflect(image.material.normal, n);
    }
    else // The sky, which takes no light.
    {
        image.material = {};
        image.material.roughness = 1.0;
        image.geometric = directionToViewer(frame, mirroredPoint(plane, position));
        image.material.normal = image.geometric;
    }
    setExtensionDefaults(image.material);
    image.material.emission = shine / plane.share;
    image.position = mirroredPoint(plane, position);
    HistorySurface mirrorThen = beforeMotion(frame, mirrorNow);
    MirrorPlane planeThen = {mirrorThen.normal, dot(mirrorThen.normal, mirrorThen.position), float3(1.0)};
    image.motion = reprojectedMotion(frame, pixel, image.position, mirroredPoint(planeThen, before));
    return true;
}
