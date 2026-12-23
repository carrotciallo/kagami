// SPDX-License-Identifier: Apache-2.0
// Brows and lashes that show through the hair in front of them (docs/rendering.md §4.6, RFC 0003
// §3.3). A rasterizer draws them again over the hair; here a ray goes on from the hair, away from the
// camera, and what it finds becomes a pigment on the hair: it takes part of the hair's colors and
// highlights, and the hair's light, motion and depth stay. So nothing has to be shaded, denoised
// or reprojected a second time.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/material.slang";
import "common/trace.slang";

// Meters behind the hair; what lies in the last quarter fades out.
static const float kThroughHairReach = 0.1;
// Brows are drawn on the skin or just above it, and must not be hidden by it.
static const float kSkinTolerance = 1e-3;

// The shade color of `t` at `s`, in Rec.2020.
float3 toonShadeColor(ToonRecord t, uint sampler, Surface s)
{
    float3 shade = t.shadeColor;
    if (t.shadeMultiplyTexture != 0)
    {
        shade *= sampleTexture(t.shadeMultiplyTexture, sampler, s, 0.0).rgb;
    }
    return max(rec709ToRec2020(shade), float3(0.0));
}

// Whether anything but toon hair blocks the segment.
bool blockedBehindHair(FrameConstants* frame, RayDesc ray)
{
    // Opaque instances have to come up as candidates too, so that hair can be passed.
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> query;
    query.TraceRayInline(gAccelerationStructures[NonUniformResourceIndex(frame.tlas)],
                         RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, kTlasMaskOpaque, ray);
    while (query.Proceed())
    {
        uint instance = query.CandidateInstanceID();
        uint material = frame.instances[instance].material;
        uint flags = frame.materials[material].flags;
        bool hair = (flags & kMaterialToon) != 0 && frame.toonMaterials[material].model == kToonHair;
        bool covered = (flags & kMaterialAlphaModeMask) != kAlphaModeMask ||
                       cutoutCovered(frame, instance, query.CandidatePrimitiveIndex(),
                                     query.CandidateTriangleBarycentrics(), 0.0);
        if (!hair && covered)
        {
            query.CommitNonOpaqueTriangleHit();
        }
    }
    return query.CommittedStatus() != COMMITTED_NOTHING;
}

struct HairPigment
{
    float amount; // Share of the hair that it covers.
    float3 baseColor;
    float3 shadeColor;
};

// `origin` lies behind the hair and `direction` points away from the camera.
HairPigment pigmentBehindHair(FrameConstants* frame, float3 origin, float3 direction)
{
    HairPigment none = {};
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = kThroughHairReach;
    TraceHit hit;
    if (!traceClosest(frame, ray, kTlasMaskThroughHair, 0.0, hit))
    {
        return none;
    }
    InstanceRecord record = frame.instances[hit.instance];
    float2 b = hit.barycentrics;
    Surface s = interpolateSurface(frame, hit.instance,
                                   primitiveIndices(frame.meshes[record.mesh], record.blasLod, hit.primitive),
                                   float3(1.0 - b.x - b.y, b.x, b.y), direction);
    ray.TMax = hit.distance - kSkinTolerance;
    if (!s.frontFace || (ray.TMax > 0.0 && blockedBehindHair(frame, ray)))
    {
        return none;
    }
    ToonRecord t = frame.toonMaterials[s.material];
    MaterialSample m = evaluateMaterial(frame, s, 0.0);
    HairPigment p;
    p.amount = t.throughHair * saturate(4.0 * (1.0 - hit.distance / kThroughHairReach));
    p.baseColor = m.baseColor * (1.0 - m.metallic);
    p.shadeColor = toonShadeColor(t, frame.materials[s.material].sampler, s) * (1.0 - m.metallic);
    return p;
}
