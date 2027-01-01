// SPDX-License-Identifier: Apache-2.0
// Around the network that reconstructs the frame (docs/rendering.md §7.5):
//   inputs   what every one reads: pre-exposed colour, depth, motion with that of the sky
//   guides   what Open Image Denoise reads instead: the light without the albedo, and the surfaces that show
//   output   its result as scene radiance, or this frame's nearest samples if it did not run

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/signals.slang";

[[vk::push_constant]] ConstantBuffer<NetworkParams> gParams;
[[vk::push_constant]] ConstantBuffer<NetworkGuidesParams> gGuides;

struct NetworkPixel
{
    float depth;   // NetworkParams::depth.
    float3 motion; // reprojectedMotion().
};

// `position`: GBufferSlots::position at `pixel`, `motion` that of its surface.
NetworkPixel networkPixel(FrameConstants* frame, uint2 pixel, float4 position, float3 motion)
{
    NetworkPixel p = {};
    p.motion = motion;
    if (position.w <= 0.0)
    {
        // The sky: reproject the view direction, a point at infinity.
        float2 raster = float2(pixel) + 0.5;
        float4 clip = previousSkyClip(frame, raster);
        p.motion = clip.w > 0.0
                       ? float3((clip.xy / clip.w * 0.5 + 0.5) * float2(frame.extent) - (raster + frame.jitter), 0.0)
                       : float3(-1e4, -1e4, 0.0);
        return p;
    }
    if (orthographic(frame)) // Vendor code expects the depth of a perspective view.
    {
        float zNear = -frame.frustumPlanes[4].w;
        p.depth = zNear / max(position.w, zNear);
        return p;
    }
    float4 clip = mul(frame.viewProjection, float4(position.xyz, 1.0));
    p.depth = clip.z / clip.w;
    return p;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void networkInputsMain(uint3 id : SV_DispatchThreadID)
{
    FrameConstants* frame = gParams.frame;
    if (any(id.xy >= frame.extent))
    {
        return;
    }
    if (gParams.color != 0) // Frame generation alone does not read it.
    {
        float4 radiance = gStorageTextures[gParams.radiance][id.xy];
        float3 color = min(radiance.rgb * gParams.exposure, float3(6e4));
        gStorageTextures[gParams.color][id.xy] = float4(color, radiance.a);
    }

    NetworkPixel p = networkPixel(frame, id.xy, gStorageTextures[gParams.position][id.xy],
                                gStorageTextures[gParams.motion][id.xy].xyz);
    gStorageTextures[gParams.depth][id.xy] = float4(p.depth);
    gStorageTextures[gParams.networkMotion][id.xy] = float4(p.motion, 0.0);
}

// How the pixel that glass shows changes from one pixel to the next along `step`; `step` itself where that is unknown,
// as in a pane.
float2 placeStep(FrameConstants* frame, uint2 pixel, float2 place, int2 step)
{
    int2 next = int2(pixel) + step;
    next = all(next < int2(frame.extent)) ? next : max(int2(pixel) - step, int2(0));
    float2 other = gStorageTextures[gGuides.place][next].xy;
    float2 change = (other - place) * float(dot(next - int2(pixel), step));
    return other.x >= 0.0 && length(change) < kMaxPlaceStep ? change : float2(step);
}

static const float kMaxPlaceStep = 32.0; // Pixels: beyond it the neighbour shows something else.
static const float kLeastPlaceStep = 0.2; // Below it the image is so large that the glass's motion decides.

static const float kLeastTint = 0.04;
static const float kBlendedTint = 0.5; // That of fog and of what blends over a surface, whose albedo nothing tells.

// The network gets the light alone, as on white surfaces, and networkOutputMain gives it the albedo of the native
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
    // What shines goes into the tint too: the network would spread a lamp a thousand times as bright as the wall
    // behind it over its edge.
    float exposed = p.exposure / frame.exposure; // The signals have the exposure of the frame.
    float3 own = shineTint(gStorageTextures[p.emission][pixel] * float4(float3(exposed), 1.0));
    float3 diffuse = gStorageTextures[p.diffuseAlbedo][pixel].rgb;
    float3 specular = gStorageTextures[p.specularAlbedo][pixel].rgb;
    if (p.visibility != kNoSignal && gStorageTexturesUint[p.visibility][pixel].x != kInvalidInstance)
    {
        float4 through = gStorageTextures[p.through][pixel];
        float4 place = gStorageTextures[p.place][pixel];
        float2 glassMotion = gStorageTextures[p.glassMotion][pixel].xy;
        NetworkPixel v;
        if (place.x >= 0.0 && place.w > 0.0)
        {
            uint2 at = uint2(place.xy);
            normal = gStorageTextures[p.normal][at];
            own = through.rgb * shineTint(gStorageTextures[p.emission][at] * float4(float3(exposed), 1.0));
            diffuse = through.rgb * gStorageTextures[p.diffuseAlbedo][at].rgb;
            specular = through.rgb * gStorageTextures[p.specularAlbedo][at].rgb + through.a;
            v = networkPixel(frame, at, gStorageTextures[p.position][at], gStorageTextures[p.motion][at].xyz);
            // The glass takes its image along, and what it shows moves within that by as much as the motions differ.
            float2 dx = placeStep(frame, pixel, place.xy, int2(1, 0));
            float2 dy = placeStep(frame, pixel, place.xy, int2(0, 1));
            float2 apart = v.motion.xy - glassMotion;
            float2 t = float2(dot(dx, apart), dot(dy, apart)); // Least squares, damped.
            float a = dot(dx, dx) + kLeastPlaceStep * kLeastPlaceStep;
            float b = dot(dx, dy);
            float c = dot(dy, dy) + kLeastPlaceStep * kLeastPlaceStep;
            v.motion.xy = glassMotion + float2(c * t.x - b * t.y, a * t.y - b * t.x) / (a * c - b * b);
        }
        else // Rough glass shows its own surface.
        {
            normal = gStorageTextures[p.guide][pixel];
            own = float3(0.0);
            diffuse = through.rgb;
            specular = float3(through.a);
            float2 raster = float2(pixel) + 0.5;
            float3 position = cameraRayOrigin(frame, raster) + cameraRay(frame, raster) * place.z;
            float depthChange = reprojectedMotion(frame, pixel, position, position).z; // Of glass at rest.
            v = networkPixel(frame, pixel, float4(position, place.z), float3(glassMotion, depthChange));
        }
        gStorageTextures[p.depth][pixel] = float4(v.depth);
        gStorageTextures[p.networkMotion][pixel] = float4(v.motion, 0.0);
    }
    else if (p.image != kNoSignal && gStorageTextures[p.specular][pixel].a > 0.0)
    {
        // A mirror shows an image, which moves unlike the mirror. Its albedo in the tint gained nothing.
        float4 image = gStorageTextures[p.image][pixel];
        float2 raster = float2(pixel) + 0.5;
        float3 position = cameraRayOrigin(frame, raster) + cameraRay(frame, raster) * image.w;
        NetworkPixel v = networkPixel(frame, pixel, float4(position, image.w), image.xyz);
        gStorageTextures[p.depth][pixel] = float4(v.depth);
        gStorageTextures[p.networkMotion][pixel] = float4(v.motion, 0.0);
    }
    float4 color = gStorageTextures[p.color][pixel];
    // Fog, and what blends over the surface.
    float kept = color.a * (1.0 - (p.blended != kNoSignal ? gStorageTextures[p.blended][pixel].a : 0.0));
    own *= kept;
    specular *= kept;
    diffuse = diffuse * kept + kBlendedTint * (1.0 - kept);
    float3 tint = clamp(diffuse + specular + own, float3(kLeastTint), float3(6e4));
    diffuse /= tint;
    specular /= tint;
    gStorageTextures[p.color][pixel] = float4(min(color.rgb / tint, float3(6e4)), 1.0);
    gStorageTextures[p.tint][pixel] = float4(tint, 1.0);
    gStorageTextures[p.outNormal][pixel] = normal;
    gStorageTextures[p.outDiffuseAlbedo][pixel] = float4(diffuse, 1.0);
    gStorageTextures[p.outSpecularAlbedo][pixel] = float4(specular, 1.0);
}

// The light at a native pixel. Without the albedo it is so smooth that the network need not work at the native extent.
float3 networkLight(FrameConstants* frame, uint2 pixel)
{
    float2 uv = (float2(pixel) + 0.5) / float2(frame.nativeExtent);
    return gSampledTextures[gParams.result].SampleLevel(gSamplers[frame.clampSampler], uv, 0.0).rgb;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void networkOutputMain(uint3 id : SV_DispatchThreadID)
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
    float3 tint = gParams.tint != kNoSignal ? tintFromHistory(gStorageTextures[gParams.tint][id.xy].rgb)
                                                 : float3(1.0);
    gStorageTextures[gParams.output][id.xy] = float4(max(color, float3(0.0)) * tint / gParams.exposure, 1.0);
}
