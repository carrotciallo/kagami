// SPDX-License-Identifier: Apache-2.0
// G-buffer decoding shared by the lighting passes (layout written by resolve.slang).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/geometry.slang";
import "common/color.slang";
import "common/material.slang";
import "common/octahedral.slang";
import "common/toon.slang";
import "kagami/shader_lib/passes.slang";

static const float kGBufferPullback = 1e-4;

struct GBufferPixel
{
    bool valid;
    float3 position;
    float3 geometricNormal;
    // docs/geometry.md §4.4: the rasterized cluster may lie this far (world units) from the
    // surface the BLAS holds; `position` is pushed that far along geometricNormal, the camera's
    // side, so rays leaving the front start outside both.
    float lodOffset;
    // Towards the camera from the rasterized point. Not from `position`: at grazing view the push
    // turns the view direction by up to lodOffset / distance, enough to put it below a shading
    // normal that resolve kept facing the camera, and the BSDF would then return zero (#253).
    float3 v;
    bool toon; // The toon passes shade the key light here (docs/rendering.md §4.6).
    float3 mirror; // Unit normal of the flat mirror that shows the surface, or 0: reflect(x, mirror) is x in the image.
    MaterialSample material;
};

// What a pixel shows in a flat mirror (docs/rendering.md §5.3) is in the G-buffer where its image is, behind the
// mirror: position and both normals. So depth, motion and the likeness of neighbours are those of any surface, and only
// what sends out rays has to turn it back.
struct MirrorPlane
{
    float3 normal;
    float offset; // Of its points along the normal.
    float3 share; // Of the light that the mirror and the panes before the surface let pass.
};

uint4 packMirror(MirrorPlane m)
{
    return uint4(packOctahedral(m.normal), asuint(m.offset), packHalfPair(m.share.rg), packHalfPair(float2(m.share.b, 1.0)));
}

// False for a pixel that shows its surface itself.
bool mirrorPlaneAt(uint slot, uint2 pixel, out MirrorPlane m)
{
    uint4 packed = gStorageTexturesUint[slot][pixel];
    m.normal = unpackOctahedral(packed.x);
    m.offset = asfloat(packed.y);
    m.share = float3(unpackHalfPair(packed.z), unpackHalfPair(packed.w).x);
    return packed.w != 0;
}

float3 mirroredPoint(MirrorPlane m, float3 p)
{
    return p - 2.0 * (dot(p, m.normal) - m.offset) * m.normal;
}

// The share of the light of a pixel that reaches the camera from its surface.
float3 mirrorShare(uint slot, uint2 pixel)
{
    MirrorPlane m;
    return mirrorPlaneAt(slot, pixel, m) ? m.share : float3(1.0);
}

static const float kFarImage = 6e4; // Meters: that of the sky in a mirror, in the range of f16.
static const float kSkyInMirror = 0.99 * kFarImage; // From here on.

// Position from which rays leave the back of a G-buffer pixel: the pull towards the camera undone
// and the LOD offset moved to the back side.
float3 gbufferBackPosition(float3 position, float3 geometric, float lodOffset)
{
    return (position - lodOffset * geometric) / (1.0 - kGBufferPullback) - lodOffset * geometric;
}

// `extended`: the material has the M6 lobes, which the G-buffer does not carry; the pixel comes without them. True in
// kernels that do not know them, too, which leave the pixel to others.
GBufferPixel loadCoreGBuffer(FrameConstants* frame, GBufferSlots slots, uint2 pixel, out bool extended)
{
    extended = false;
    float4 position = gStorageTextures[slots.position][pixel];
    GBufferPixel g = {};
    if (position.w <= 0.0)
    {
        return g;
    }
    float4 normal = gStorageTextures[slots.normal][pixel];
    float4 geometric = gStorageTextures[slots.geometric][pixel];
    float4 albedo = gStorageTextures[slots.albedo][pixel];
    g.valid = true;
    // Raster coverage snaps vertices to the subpixel grid while the position is interpolated at the
    // exact pixel centre, so at a crease the visible point can lie micrometres behind the surface
    // meeting it there, and every ray leaving it starts occluded. Pulling it towards the camera by
    // kGBufferPullback of its distance puts it back in front.
    g.lodOffset = gStorageTextures[slots.lodOffset][pixel].x;
    g.position = position.xyz * (1.0 - kGBufferPullback) + g.lodOffset * geometric.xyz;
    g.v = directionToViewer(frame, position.xyz);
    g.geometricNormal = geometric.xyz;
    g.material.baseColor = albedo.rgb;
    g.material.alpha = 1.0;
    g.material.specular = albedo.w;
    g.material.metallic = geometric.w;
    g.material.roughness = normal.w;
    // The stored f16 normal is up to 5e-4 too long or short. A narrow GGX lobe turns that into noise:
    // its peak depends on 1 - (n.h)^2 at the scale of alpha^2.
    g.material.normal = normalize(normal.xyz);
    setExtensionDefaults(g.material);
    g.material.emission = float3(0.0);
    uint2 vis = gStorageTexturesUint[slots.visibility][pixel].xy;
    g.toon = toonShaded(frame, vis.x);
    g.mirror = float3(0.0);
    if (g.lodOffset < 0.0)
    {
        MirrorPlane m;
        mirrorPlaneAt(slots.mirror, pixel, m);
        g.mirror = m.normal;
        g.position = mirroredPoint(m, g.position - g.lodOffset * geometric.xyz);
        g.v = reflect(g.v, m.normal);
        g.geometricNormal = reflect(g.geometricNormal, m.normal);
        g.material.normal = reflect(g.material.normal, m.normal);
        g.lodOffset = 0.0;
        g.toon = false;
        return g; // Without the M6 lobes.
    }
    extended = (frame.materials[frame.instances[vis.x].material].flags & kMaterialExtension) != 0;
    return g;
}

// A material with the M6 lobes is evaluated again from the VisBuffer, as resolve did (docs/rendering.md §3.1);
// transmission stays off, because the real-time passes shade transmissive surfaces as opaque.
void extendMaterial(FrameConstants* frame, GBufferSlots slots, uint2 pixel, inout GBufferPixel g)
{
    uint2 vis = gStorageTexturesUint[slots.visibility][pixel].xy;
    MaterialSample m = evaluateMaterial(frame, visBufferSurface(frame, vis, pixel), 0.0);
    m.normal = g.material.normal;
    m.transmission = 0.0;
    m.thickness = 0.0;
    m.emission = float3(0.0);
    g.material = m;
}

GBufferPixel loadGBuffer(FrameConstants* frame, GBufferSlots slots, uint2 pixel)
{
    bool extended;
    GBufferPixel g = loadCoreGBuffer(frame, slots, pixel, extended);
    if (kExtendedMaterials && extended)
    {
        extendMaterial(frame, slots, pixel, g);
    }
    return g;
}
