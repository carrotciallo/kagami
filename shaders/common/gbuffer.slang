// SPDX-License-Identifier: Apache-2.0
// G-buffer decoding shared by the lighting passes (layout written by resolve.slang).

import "kagami/shader_lib/bindless.slang";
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

GBufferPixel loadGBuffer(GBufferSlots slots, uint2 pixel)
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
    // The G-buffer carries only the core metallic-roughness inputs; the ReSTIR passes (M2) read
    // the full material through its id instead.
    setExtensionDefaults(g.material);
    g.material.emission = float3(0.0);
    return g;
}
