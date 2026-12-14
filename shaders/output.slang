// SPDX-License-Identifier: Apache-2.0
// Display rendering transform and output encoding (Charter §11.2, §13 stages 6 and 8).
//   drtMain:    scene radiance (linear Rec.2020 nits) x exposure -> AP0 -> ACES 2.0 Output
//               Transform -> HUDlessColor: display-referred linear light in the output primaries
//               (Rec.709 for SDR, Rec.2020 for HDR10), in cd/m^2.
//   encodeMain: the single output encoding: sRGB (SDR, 100 cd/m^2 white), ST 2084 PQ (HDR10) or
//               scRGB (linear Rec.709, 1.0 per 80 cd/m^2, negative values kept).
// Mirror-0 has no UI target, so stage 7 composition is the identity (docs/prototype.md §6).

import "kagami/shader_lib/aces.slang";
import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/aces.slang";
import "common/color.slang";
import "common/random.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<DrtParams> gDrt;

[shader("compute")]
[numthreads(8, 8, 1)]
void drtMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gDrt.frame;
    if (any(id.xy >= frame.nativeExtent))
    {
        return;
    }
    float3 display;
    if (gDrt.view == kViewInstanceIds)
    {
        // The VisBuffer is internal: take the internal pixel under this native one.
        uint2 internal = uint2((float2(id.xy) + 0.5) * float2(frame.extent) / float2(frame.nativeExtent));
        uint instance = gStorageTexturesUint[gDrt.visibility][internal].x;
        uint hash = pcgHash(instance);
        display = instance == kInvalidInstance
                      ? float3(0.0)
                      : float3(float(hash & 0xFFu), float((hash >> 8) & 0xFFu), float((hash >> 16) & 0xFFu)) *
                            (kAcesRefLuminance / 255.0);
    }
    else
    {
        float3 scene = gStorageTextures[gDrt.radiance][id.xy].rgb * frame.exposure;
        float3 aces = mul(gDrt.aces.workingToAp0, scene);
        display = max(acesOutputTransformFwd(aces, gDrt.aces), float3(0.0)) * kAcesRefLuminance;
    }
    gStorageTextures[gDrt.hudless][id.xy] = float4(display, 1.0);
}

[[vk::push_constant]] ConstantBuffer<EncodeParams> gEncode;

[shader("compute")]
[numthreads(8, 8, 1)]
void encodeMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gEncode.extent))
    {
        return;
    }
    float3 nits;
    if (gEncode.testPattern != 0)
    {
        static const float kBands[4] = { 100.0, 203.0, 400.0, 1000.0 };
        nits = float3(kBands[min(id.x * 4 / gEncode.extent.x, 3u)]);
    }
    else
    {
        nits = gStorageTextures[gEncode.hudless][id.xy].rgb;
    }
    float3 encoded;
    if (gEncode.encoding == kEncodingPq)
    {
        encoded = float3(pqEncode(nits.r), pqEncode(nits.g), pqEncode(nits.b));
    }
    else if (gEncode.encoding == kEncodingScrgb)
    {
        encoded = mul(kRec2020ToRec709, nits) / 80.0;
    }
    else
    {
        float3 relative = nits / kAcesRefLuminance;
        encoded = float3(srgbEncode(relative.r), srgbEncode(relative.g), srgbEncode(relative.b));
    }
    gStorageTextures[gEncode.target][id.xy] = float4(encoded, 1.0);
}
