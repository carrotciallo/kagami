// SPDX-License-Identifier: Apache-2.0
// Around a vendor's upscaler (docs/rendering.md §7.5):
//   inputs   what every one of them reads: pre-exposed colour, depth, motion with that of the sky
//   output   its result as scene radiance, or this frame's nearest samples if it did not run

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/geometry.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<VendorUpscaleParams> gParams;
[[vk::push_constant]] ConstantBuffer<NetworkGuidesParams> gGuides;

struct VendorPixel
{
    float depth;       // VendorUpscaleParams::depth.
    float2 motion;     // Previous minus current pixel.
    float depthChange; // Previous minus current distance along the view, of a still point.
};

// `position`: GBufferSlots::position at `pixel`, `motion` that of its surface.
VendorPixel vendorPixel(FrameConstants* frame, uint2 pixel, float4 position, float2 motion)
{
    VendorPixel p = {};
    p.motion = motion;
    if (position.w <= 0.0)
    {
        // The sky: reproject the view direction, a point at infinity.
        float2 raster = float2(pixel) + 0.5;
        float4 clip = previousSkyClip(frame, raster);
        p.motion = clip.w > 0.0
                       ? (clip.xy / clip.w * 0.5 + 0.5) * float2(frame.extent) - (raster + frame.jitter)
                       : float2(-1e4);
        return p;
    }
    float4 clip = mul(frame.viewProjection, float4(position.xyz, 1.0));
    p.depth = clip.z / clip.w;
    p.depthChange = mul(frame.prevViewProjection, float4(position.xyz, 1.0)).w - clip.w;
    if (orthographic(frame)) // Vendor code expects the depth of a perspective view.
    {
        float zNear = -frame.frustumPlanes[4].w;
        p.depth = zNear / max(position.w, zNear);
    }
    return p;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void vendorInputsMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    if (gParams.color != 0) // Frame generation alone does not read it.
    {
        float3 color = min(gStorageTextures[gParams.radiance][id.xy].rgb * frame.exposure, float3(6e4));
        gStorageTextures[gParams.color][id.xy] = float4(color, 1.0);
    }

    VendorPixel p = vendorPixel(frame, id.xy, gStorageTextures[gParams.position][id.xy],
                                gStorageTextures[gParams.motion][id.xy].xy);
    gStorageTextures[gParams.depth][id.xy] = float4(p.depth);
    gStorageTextures[gParams.vendorMotion][id.xy] = float4(p.motion, p.depthChange, 0.0);
}

// How the pixel that glass shows changes from one pixel to the next along `step`; `step` itself where that is unknown,
// as in a pane.
float2 placeStep(FrameConstants* frame, uint2 pixel, float2 place, int2 step)
{
    int2 next = int2(pixel) + step;
    next = all(next < int2(frame.extent)) ? next : int2(pixel) - step;
    float2 other = gStorageTextures[gGuides.place][next].xy;
    float2 change = (other - place) * float(dot(next - int2(pixel), step));
    return other.x >= 0.0 && length(change) < kMaxPlaceStep ? change : float2(step);
}

static const float kMaxPlaceStep = 32.0; // Pixels: beyond it the neighbour shows something else.
static const float kLeastPlaceStep = 0.2; // Below it the image is so large that the glass's motion decides.

static const float kLeastTint = 0.04;

// The network gets the light alone, as on white surfaces, and vendorOutputMain gives it the albedo of the native
// pixels (tint_upscale): a network takes a faint texture under noise for noise. Where glass shows a pixel of the
// opaque image, the network gets the surface there: its albedo by the share that the glass lets through, its normal
// and depth, and the motion of its image in the glass.
[shader("compute")]
[numthreads(8, 8, 1)]
void networkGuidesMain(uint3 id : SV_DispatchThreadID)
{
    NetworkGuidesParams p = gGuides;
    FrameConstants* frame = p.frame;
    uint2 pixel = id.xy;
    if (any(pixel >= frame.extent))
    {
        return;
    }
    float4 normal = gStorageTextures[p.normal][pixel];
    // The sky is light itself. With the least tint it would outshine what stands before it, along all edges.
    float3 sky = float3(gStorageTextures[p.position][pixel].w <= 0.0 ? 1.0 : 0.0);
    float3 diffuse = gStorageTextures[p.diffuseAlbedo][pixel].rgb;
    float3 specular = gStorageTextures[p.specularAlbedo][pixel].rgb;
    if (p.visibility != kNoSignal && gStorageTexturesUint[p.visibility][pixel].x != kInvalidInstance)
    {
        float4 through = gStorageTextures[p.through][pixel];
        float4 place = gStorageTextures[p.place][pixel];
        float2 own = gStorageTextures[p.glassMotion][pixel].xy;
        VendorPixel v;
        if (place.x >= 0.0 && place.w > 0.0)
        {
            uint2 at = uint2(place.xy);
            normal = gStorageTextures[p.normal][at];
            sky = gStorageTextures[p.position][at].w <= 0.0 ? through.rgb : float3(0.0);
            diffuse = through.rgb * gStorageTextures[p.diffuseAlbedo][at].rgb;
            specular = through.rgb * gStorageTextures[p.specularAlbedo][at].rgb + through.a;
            v = vendorPixel(frame, at, gStorageTextures[p.position][at], gStorageTextures[p.motion][at].xy);
            // The glass takes its image along, and what it shows moves within that by as much as the motions differ.
            float2 dx = placeStep(frame, pixel, place.xy, int2(1, 0));
            float2 dy = placeStep(frame, pixel, place.xy, int2(0, 1));
            float2 apart = v.motion - own;
            float2 t = float2(dot(dx, apart), dot(dy, apart)); // Least squares, damped.
            float a = dot(dx, dx) + kLeastPlaceStep * kLeastPlaceStep;
            float b = dot(dx, dy);
            float c = dot(dy, dy) + kLeastPlaceStep * kLeastPlaceStep;
            v.motion = own + float2(c * t.x - b * t.y, a * t.y - b * t.x) / (a * c - b * b);
        }
        else // Rough glass shows its own surface.
        {
            normal = gStorageTextures[p.guide][pixel];
            sky = float3(0.0);
            diffuse = through.rgb;
            specular = float3(through.a);
            float2 raster = float2(pixel) + 0.5;
            float3 position = cameraRayOrigin(frame, raster) + cameraRay(frame, raster) * place.z;
            v = vendorPixel(frame, pixel, float4(position, place.z), own);
        }
        gStorageTextures[p.depth][pixel] = float4(v.depth);
        gStorageTextures[p.vendorMotion][pixel] = float4(v.motion, v.depthChange, 0.0);
    }
    float3 tint = max(diffuse + specular + sky, float3(kLeastTint));
    diffuse /= tint;
    specular /= tint;
    float3 color = min(gStorageTextures[p.color][pixel].rgb / tint, float3(6e4));
    gStorageTextures[p.color][pixel] = float4(color, 1.0);
    gStorageTextures[p.tint][pixel] = float4(tint, 1.0);
    gStorageTextures[p.outNormal][pixel] = normal;
    gStorageTextures[p.outDiffuseAlbedo][pixel] = float4(diffuse, 1.0);
    gStorageTextures[p.outSpecularAlbedo][pixel] = float4(specular, 1.0);
}

// The light at a native pixel. Without the albedo it is so smooth that the network need not work at the native extent.
float3 networkLight(FrameConstants* frame, uint2 pixel)
{
    float2 uv = (float2(pixel) + 0.5) / float2(frame.nativeExtent);
    return gSampledTextures[gParams.result].SampleLevel(gSamplers[frame.linearSampler], uv, 0.0).rgb;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void vendorOutputMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.nativeExtent))
    {
        return;
    }
    float3 color;
    if (gParams.upscaled != 0)
    {
        color = gParams.tint != kNoSignal ? networkLight(frame, id.xy) : gStorageTextures[gParams.result][id.xy].rgb;
    }
    else
    {
        float2 q = (float2(id.xy) + 0.5) * float2(frame.extent) / float2(frame.nativeExtent);
        int2 nearest = clamp(int2(floor(q - frame.jitter)), int2(0), int2(frame.extent) - 1);
        color = gStorageTextures[gParams.color][nearest].rgb;
    }
    float3 tint = gParams.tint != kNoSignal ? gStorageTextures[gParams.tint][id.xy].rgb : float3(1.0);
    gStorageTextures[gParams.output][id.xy] = float4(max(color, float3(0.0)) * tint / frame.exposure, 1.0);
}
