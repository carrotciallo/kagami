// SPDX-License-Identifier: Apache-2.0
// Real-time subsurface scattering (docs/rendering.md §14), High and Ultra: after the lighting
// passes, each subsurface pixel replaces its diffuse signal with kSubsurfaceProbes Burley probes
// (common/subsurface.slang). At each exit point, one NEE sample plus the radiance cache give the
// light a unit-albedo Lambert lobe sends out.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/radiance_cache.slang";
import "common/random.slang";
import "common/signals.slang";
import "common/subsurface.slang";

[[vk::push_constant]] ConstantBuffer<SubsurfaceParams> gParams;

static const uint kSubsurfaceProbes = 1;
// Below this diffuse albedo the cache says too little about the light an exit receives.
static const float kMinExitAlbedo = 0.02;

[shader("compute")]
[numthreads(8, 8, 1)]
void subsurfaceMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    uint instance = gStorageTexturesUint[gParams.gbuffer.visibility][id.xy].x;
    if (instance == kInvalidInstance)
    {
        return;
    }
    uint material = frame.instances[instance].material;
    if ((frame.materials[material].flags & kMaterialSubsurface) == 0)
    {
        return;
    }
    // x_o from the G-buffer; the mean free path is untextured, so no material evaluation.
    float3 position = gStorageTextures[gParams.gbuffer.position][id.xy].xyz;
    float3 normal = gStorageTextures[gParams.gbuffer.normal][id.xy].xyz;
    float3 baseColor = gStorageTextures[gParams.gbuffer.albedo][id.xy].rgb;
    float3 meanFreePath = max(rec709ToRec2020(frame.materialExtensions[material].subsurfaceRadius), float3(0.0));
    // The demodulation factor is the diffuse albedo SSS replaces (diffuse transmission aside).
    SignalSlots slots = gParams.signals;
    float3 albedo = gStorageTextures[slots.diffuseAlbedo][id.xy].rgb;
    bool direct = (frame.flags & kFrameDirectLighting) != 0;
    bool indirect = (frame.flags & kFrameIndirectLighting) != 0;

    Random random = Random(id.xy, frame.frameIndex, kRandomSubsurface);
    SubsurfaceFrame f = subsurfaceFrame(position, normal, meanFreePath, baseColor, instance);
    float3 light = float3(0.0);
    for (uint i = 0; i < kSubsurfaceProbes; ++i)
    {
        SubsurfaceExit exit;
        if (!sampleSubsurfaceExit(frame, f, random, exit))
        {
            continue;
        }
        // Real time shades exits with the interpolated normal and takes x_o's albedo to read
        // the cache, which stores diffuse radiance after the exit's albedo.
        Surface x = exit.surface;
        float3 n = dot(x.normal, x.geometricNormal) > 0.0 ? x.normal : x.geometricNormal;
        float3 exitLight = direct ? lambertDirect(frame, x, n, random) : float3(0.0);
        float3 cached;
        if (indirect && all(albedo > kMinExitAlbedo) && cacheLookup(frame, x.position, x.geometricNormal, cached))
        {
            exitLight += cached / albedo;
        }
        light += exit.weight * exitLight;
    }
    // Replaces what the lighting passes added through the Lambert lobe; the specular signal stays.
    float4 current = gStorageTextures[slots.diffuse][id.xy];
    float3 demodulated = light * (frame.exposure / float(kSubsurfaceProbes));
    gStorageTextures[slots.diffuse][id.xy] = float4(min(demodulated, float3(kMaxSignal)), current.a);
}
