// SPDX-License-Identifier: Apache-2.0
// G-buffer decoding shared by the lighting passes (layout written by resolve.slang).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/geometry.slang";
import "common/material.slang";
import "kagami/shader_lib/passes.slang";

static const float kGBufferPullback = 1e-4;

struct GBufferPixel
{
    bool valid;
    float3 position;
    float3 geometricNormal;
    MaterialSample material;
};

GBufferPixel loadGBuffer(FrameConstants* frame, GBufferSlots slots, uint2 pixel)
{
    float4 position = gStorageTextures[slots.position][pixel];
    float4 normal = gStorageTextures[slots.normal][pixel];
    float4 geometric = gStorageTextures[slots.geometric][pixel];
    float4 albedo = gStorageTextures[slots.albedo][pixel];
    GBufferPixel g;
    g.valid = position.w > 0.0;
    // Raster coverage snaps vertices to the subpixel grid while the position is interpolated at the
    // exact pixel centre, so at a crease the visible point can lie micrometres behind the surface
    // meeting it there, and every ray leaving it starts occluded. Pulling it towards the camera by
    // kGBufferPullback of its distance puts it back in front.
    g.position = position.xyz * (1.0 - kGBufferPullback);
    g.geometricNormal = geometric.xyz;
    g.material.baseColor = albedo.rgb;
    g.material.alpha = 1.0;
    g.material.specular = albedo.w;
    g.material.metallic = geometric.w;
    g.material.roughness = normal.w;
    g.material.normal = normal.xyz;
    setExtensionDefaults(g.material);
    g.material.emission = float3(0.0);
    if (!kExtendedMaterials || !g.valid)
    {
        return g;
    }
    // The G-buffer carries only the core metallic-roughness inputs. A material with the M6 lobes is
    // evaluated again from the VisBuffer, as resolve did (docs/rendering.md §3.1); transmission stays
    // off, because the real-time passes shade transmissive surfaces as opaque.
    uint2 vis = gStorageTexturesUint[slots.visibility][pixel].xy;
    if ((frame.materials[frame.instances[vis.x].material].flags & kMaterialExtension) != 0)
    {
        MaterialSample m = evaluateMaterial(frame, visBufferSurface(frame, vis, pixel), 0.0);
        m.normal = g.material.normal;
        m.transmission = 0.0;
        m.thickness = 0.0;
        m.emission = float3(0.0);
        g.material = m;
    }
    return g;
}
