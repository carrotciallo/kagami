// SPDX-License-Identifier: Apache-2.0
// Editor solid view shading (RFC 0006 §3.8): shades the resolved Visibility Buffer with a fixed
// headlight at the camera. Builds no acceleration structure and traces no ray; emitters show their
// color, translucent surfaces blend at a fixed opacity over neutral gray (#242424), and
// entityColor mode tints each surface by a hash of its entity id.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/random.slang";

[[vk::push_constant]] ConstantBuffer<SolidParams> gParams;

// Neutral darkroom gray (#242424 sRGB, RFC 0006 §6) in linear Rec.2020 (achromatic).
float3 solidBackground()
{
    return srgbDecode(float3(36.0 / 255.0));
}

// Deterministic pastel linear Rec.2020 color per entity id for SolidEntity mode.
float3 entityPastel(uint entity)
{
    uint h = pcgHash(entity + 1u);
    float hue = float(h & 0xFFFFu) * (6.0 / 65536.0);
    float sat = 0.45 + 0.15 * (float((h >> 16) & 0xFFu) / 255.0);
    float val = 0.72 + 0.16 * (float((h >> 24) & 0xFFu) / 255.0);
    float c = val * sat;
    float x = c * (1.0 - abs(fmod(hue, 2.0) - 1.0));
    float m = val - c;
    float3 rgb;
    if (hue < 1.0)
    {
        rgb = float3(c, x, 0.0);
    }
    else if (hue < 2.0)
    {
        rgb = float3(x, c, 0.0);
    }
    else if (hue < 3.0)
    {
        rgb = float3(0.0, c, x);
    }
    else if (hue < 4.0)
    {
        rgb = float3(0.0, x, c);
    }
    else if (hue < 5.0)
    {
        rgb = float3(x, 0.0, c);
    }
    else
    {
        rgb = float3(c, 0.0, x);
    }
    return rec709ToRec2020(srgbDecode(rgb + m));
}

[shader("compute")]
[numthreads(8, 8, 1)]
void solidMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    float3 background = solidBackground();
    uint2 vis = gStorageTexturesUint[gParams.visibility][id.xy].xy;
    if (vis.x == kInvalidInstance)
    {
        gStorageTextures[gParams.radiance][id.xy] = float4(background, 0.0);
        return;
    }
    InstanceRecord instance = frame.instances[vis.x];
    MaterialRecord material = frame.materials[instance.material];
    float3 position = gStorageTextures[gParams.position][id.xy].xyz;
    float3 normal = gStorageTextures[gParams.normal][id.xy].xyz;
    float3 viewDir = directionToViewer(frame, position);
    float normalLen = length(normal);
    float3 n = normalLen > 1e-6 ? normal / normalLen : viewDir;
    float ndotl = saturate(dot(n, viewDir));
    float shade = 0.20 + 0.80 * ndotl;

    float3 color;
    if (gParams.entityColor != 0)
    {
        color = entityPastel(instance.entity) * shade;
    }
    else
    {
        float3 albedo = gStorageTextures[gParams.albedo][id.xy].rgb;
        float3 emission = gStorageTextures[gParams.emission][id.xy].rgb;
        color = albedo * shade;
        float maxEmit = max(emission.r, max(emission.g, emission.b));
        if (maxEmit > 0.0)
        {
            float3 emitColor = maxEmit > 1.0 ? emission / maxEmit : emission;
            color = max(color, emitColor);
        }
    }
    bool translucent = ((material.flags & kMaterialAlphaModeMask) == kAlphaModeBlend) ||
                       ((material.flags & kMaterialTransmission) != 0u);
    if (translucent)
    {
        color = lerp(background, color, 0.55);
    }
    gStorageTextures[gParams.radiance][id.xy] = float4(color, 0.0);
}
