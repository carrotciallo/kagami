// SPDX-License-Identifier: Apache-2.0
// Display rendering transform and output encoding (Charter §11.2, §13 stages 6 and 8).
//   drtMain:    scene radiance (linear Rec.2020 nits) x exposure x vignette -> ACES 2.0 Output
//               Transform or AgX (docs/rendering.md §10.3) -> HUDlessColor: display-referred
//               linear light in the output primaries (Rec.709 for SDR, Rec.2020 for HDR10 and
//               scRGB), in cd/m^2.
//   encodeMain: the single output encoding: sRGB (SDR, 100 cd/m^2 white), ST 2084 PQ (HDR10) or
//               scRGB (linear Rec.709, 1.0 per 80 cd/m^2, negative values kept). It first
//               composites the UI in linear light (docs/ui.md §2.2).
//   composeMain: the same over an image that is already encoded: the presented frames of a
//               swapchain that generates some of them (docs/rendering.md §7.10).

import "kagami/shader_lib/aces.slang";
import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/aces.slang";
import "common/agx.slang";
import "common/color.slang";
import "common/post.slang";
import "common/random.slang";
import "kagami/shader_lib/passes.slang";

[[vk::push_constant]] ConstantBuffer<DrtParams> gDrt;

// ACES 2.0 renders into the limiting primaries; convert to the encoding's primaries.
float3 acesDisplay(float3 scene, AcesParams* p)
{
    float3 limited = max(acesOutputTransformFwd(mul(p.workingToAp0, scene), p), float3(0.0));
    return mul(p.limitToEncoding, limited) * kAcesRefLuminance;
}

// AgX renders Rec.2020; SDR scales its [0, 1] range to 100 cd/m^2 and clips to Rec.709.
float3 agxDisplay(float3 scene, AcesParams* p)
{
    if (p.peakLuminance <= kAcesRefLuminance)
    {
        return clamp(mul(p.workingToEncoding, agxSdr(scene, p)), 0.0, 1.0) * kAcesRefLuminance;
    }
    return mul(p.workingToEncoding, agxHdr(scene, p.peakLuminance, p));
}

// Exact 8 false-color bands of engine/agent_mcp/src/perception.cpp (stops relative to 0.18 mid grey).
float3 falseColorSrgb(float relative)
{
    if (relative < 0.18 / 64.0)
    {
        return float3(16.0, 0.0, 96.0) / 255.0;
    }
    if (relative < 0.18 / 8.0)
    {
        return float3(0.0, 64.0, 255.0) / 255.0;
    }
    if (relative < 0.18 / 2.0)
    {
        return float3(0.0, 192.0, 192.0) / 255.0;
    }
    if (relative < 0.18 * 2.0)
    {
        return float3(128.0, 128.0, 128.0) / 255.0;
    }
    if (relative < 1.0)
    {
        return float3(0.0, 192.0, 0.0) / 255.0;
    }
    if (relative < 4.0)
    {
        return float3(230.0, 230.0, 0.0) / 255.0;
    }
    if (relative < 32.0)
    {
        return float3(255.0, 128.0, 0.0) / 255.0;
    }
    return float3(255.0, 0.0, 0.0) / 255.0; // >= 32.0 (kOverdrivenRelative), +Inf, or NaN.
}

[shader("compute")]
[numthreads(8, 8, 1)]
void drtMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gDrt.frame;
    if (any(id.xy >= frame.nativeExtent))
    {
        return;
    }
    bool hasSplit = gDrt.referenceSplitX >= 0.0 && gDrt.referenceSlot != 0;
    uint splitPx = hasSplit ? uint(round(saturate(gDrt.referenceSplitX) * float(frame.nativeExtent.x))) : 0u;
    bool onDivider = hasSplit && splitPx > 0u && splitPx < frame.nativeExtent.x && id.x == splitPx;
    bool useReference = hasSplit && id.x >= splitPx;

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
    else if (gDrt.view == kViewSolid || gDrt.view == kViewSolidEntity)
    {
        // Solid view is display-relative linear Rec.2020 without scene exposure or DRT.
        float3 scene = gStorageTextures[gDrt.radiance][id.xy].rgb;
        display = clamp(mul(gDrt.aces.workingToEncoding, scene), 0.0, 1.0) * gDrt.paperWhiteNits;
    }
    else if (onDivider)
    {
        // Neutral 1px split divider (#A4A4A4 sRGB, RFC 0006 §6) at paper white.
        float dividerLinear = srgbDecode(float3(164.0 / 255.0)).x;
        display = float3(dividerLinear * gDrt.paperWhiteNits);
    }
    else if (gDrt.view == kViewFalseColor)
    {
        float3 scene = useReference ? gStorageTextures[gDrt.referenceSlot][id.xy].rgb
                                    : gStorageTextures[gDrt.radiance][id.xy].rgb;
        float relative = luminance(scene) * frame.exposure;
        float3 linear709 = srgbDecode(falseColorSrgb(relative));
        display = mul(gDrt.aces.workingToEncoding, rec709ToRec2020(linear709)) * gDrt.paperWhiteNits;
    }
    else
    {
        float3 scene = useReference ? gStorageTextures[gDrt.referenceSlot][id.xy].rgb
                                    : gStorageTextures[gDrt.radiance][id.xy].rgb;
        if (!useReference && gDrt.bloomIntensity > 0.0)
        {
            scene = withBloom(scene, id.xy, gDrt.bloom, gDrt.bloomExtent, gDrt.bloomIntensity);
        }
        scene *= frame.exposure;
        if (gDrt.vignette > 0.0)
        {
            // cos^4 of the angle off the view axis, raised to the strength (§11).
            float2 ndc = (float2(id.xy) + 0.5) / float2(frame.nativeExtent) * 2.0 - 1.0;
            float2 slope = ndc * gDrt.tanHalfFov;
            float cosine2 = 1.0 / (1.0 + dot(slope, slope));
            scene *= pow(cosine2, 2.0 * gDrt.vignette);
        }
        display = gDrt.look == kLookAgx ? agxDisplay(scene, gDrt.aces) : acesDisplay(scene, gDrt.aces);
    }
    gStorageTextures[gDrt.hudless][id.xy] = float4(display, 1.0);
}

[[vk::push_constant]] ConstantBuffer<EncodeParams> gEncode;

// `nits` in the encoding's primaries, under the premultiplied UI pixel.
float3 withUi(float3 nits, float4 ui)
{
    float3 uiNits = (gEncode.encoding == kEncodingSrgb ? ui.rgb : rec709ToRec2020(ui.rgb)) * gEncode.paperWhiteNits;
    return uiNits + nits * (1.0 - ui.a);
}

float3 encodeDisplay(float3 nits)
{
    if (gEncode.encoding == kEncodingPq)
    {
        return float3(pqEncode(nits.r), pqEncode(nits.g), pqEncode(nits.b));
    }
    if (gEncode.encoding == kEncodingScrgb)
    {
        return mul(kRec2020ToRec709, nits) / 80.0;
    }
    float3 relative = nits / kAcesRefLuminance;
    return float3(srgbEncode(relative.r), srgbEncode(relative.g), srgbEncode(relative.b));
}

float3 decodeDisplay(float3 encoded)
{
    if (gEncode.encoding == kEncodingPq)
    {
        return float3(pqDecode(encoded.r), pqDecode(encoded.g), pqDecode(encoded.b));
    }
    if (gEncode.encoding == kEncodingScrgb)
    {
        return rec709ToRec2020(encoded * 80.0);
    }
    return srgbDecode(encoded) * kAcesRefLuminance;
}

// Moves `encoded` by up to half a step of the target before it is rounded, so that a slow gradient has no
// contours: in the dark they show as patches, tinted because each channel steps elsewhere. A value that the
// target holds exactly, such as a color of the UI, stays. The pattern (interleaved gradient noise, Jimenez 2014)
// is still, and shifted between the channels so that their errors largely cancel in luminance.
float3 dither(float3 encoded, int2 pixel)
{
    if (gEncode.encoding == kEncodingScrgb)
    {
        return encoded; // A float target.
    }
    float noise = 52.9829189 * frac(dot(float2(pixel), float2(0.06711056, 0.00583715)));
    float steps = gEncode.encoding == kEncodingPq ? 1023.0 : 255.0;
    return encoded + (frac(noise + float3(0.0, 1.0, 2.0) / 3.0) - 0.5) * (0.998 / steps);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void encodeMain(uint3 id : SV_DispatchThreadID)
{
    id.xy += gEncode.origin;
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
        uint2 pixel = id.xy - gEncode.sceneOrigin; // Wraps to a large number left of it and above.
        bool inside = gEncode.hudless != 0 && all(pixel < gEncode.sceneExtent);
        nits = inside ? gStorageTextures[gEncode.hudless][pixel].rgb : float3(0.0);
    }
    if (gEncode.ui != 0)
    {
        nits = withUi(nits, gStorageTextures[gEncode.ui][id.xy]);
    }
    gStorageTextures[gEncode.target][id.xy] = float4(dither(encodeDisplay(nits), int2(id.xy) - int2(gEncode.sceneOrigin)), 1.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void composeMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gEncode.extent))
    {
        return;
    }
    float3 encoded = gStorageTextures[gEncode.hudless][id.xy].rgb;
    float4 ui = gEncode.ui != 0 ? gStorageTextures[gEncode.ui][id.xy] : float4(0.0);
    if (any(ui != 0.0))
    {
        encoded = encodeDisplay(withUi(decodeDisplay(encoded), ui));
    }
    gStorageTextures[gEncode.target][id.xy] = float4(encoded, 1.0);
}
