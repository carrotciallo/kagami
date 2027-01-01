// SPDX-License-Identifier: Apache-2.0
// G-buffer decoding shared by the lighting passes (layout written by resolve.slang).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/geometry.slang";
import "common/material.slang";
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
    MaterialSample material;
};

// Position from which rays leave the back of a G-buffer pixel: the pull towards the camera undone
// and the LOD offset moved to the back side.
float3 gbufferBackPosition(float3 position, float3 geometric, float lodOffset)
{
    return (position - lodOffset * geometric) / (1.0 - kGBufferPullback) - lodOffset * geometric;
}

// `extended`: the material has the M6 lobes, which the G-buffer does not carry; the pixel comes without them.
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
    extended = kExtendedMaterials &&
               (frame.materials[frame.instances[vis.x].material].flags & kMaterialExtension) != 0;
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
    if (extended)
    {
        extendMaterial(frame, slots, pixel, g);
    }
    return g;
}
