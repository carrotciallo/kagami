// SPDX-License-Identifier: Apache-2.0
// UI quad batcher (docs/ui.md §3), Charter §13 stage 7: every quad of the frame in one mesh draw,
// blended in submission order into UIColorAndAlpha: premultiplied linear Rec.709, 1.0 = paper
// white. Edges, clip rectangles and rounded corners have analytic coverage.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/ui.slang";
import "common/color.slang";

[[vk::push_constant]] ConstantBuffer<UiParams> gParams;

struct VertexOut
{
    float4 position : SV_Position;
    nointerpolation uint quad : TEXCOORD0;
};

[shader("mesh")]
[numthreads(kUiQuadsPerGroup, 1, 1)]
[outputtopology("triangle")]
void uiMeshMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex,
                out vertices VertexOut vertices[kUiQuadsPerGroup * 4],
                out indices uint3 triangles[kUiQuadsPerGroup * 2])
{
    uint first = group.x * kUiQuadsPerGroup;
    uint count = min(gParams.quadCount - first, kUiQuadsPerGroup);
    SetMeshOutputCounts(count * 4, count * 2);
    if (lane >= count)
    {
        return;
    }
    UiQuad quad = gParams.quads[first + lane];
    UiClip clip = gParams.clips[quad.kindClip >> 8];
    // Every pixel the clipped quad touches; the fragment shader computes how much of it.
    float2 low = floor(max(quad.position, clip.min));
    float2 high = max(ceil(min(quad.position + quad.size, clip.max)), low);
    for (uint corner = 0; corner < 4; ++corner)
    {
        float2 pixel = float2((corner & 1) != 0 ? high.x : low.x, (corner & 2) != 0 ? high.y : low.y);
        vertices[lane * 4 + corner].position = float4(pixel / float2(gParams.extent) * 2.0 - 1.0, 0.0, 1.0);
        vertices[lane * 4 + corner].quad = first + lane;
    }
    triangles[lane * 2] = lane * 4 + uint3(0, 1, 2);
    triangles[lane * 2 + 1] = lane * 4 + uint3(2, 1, 3);
}

// Area of the pixel centered at `p` inside the rectangle [low, high].
float boxCoverage(float2 p, float2 low, float2 high)
{
    float2 overlap = saturate(min(p + 0.5, high) - max(p - 0.5, low));
    return overlap.x * overlap.y;
}

// Signed distance from `p` to a rectangle of half size `extent` at the origin, with corners of
// `radius`.
float roundedBoxDistance(float2 p, float2 extent, float radius)
{
    float2 q = abs(p) - extent + radius;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;
}

float2 errorFunction(float2 x)
{
    float2 a = abs(x);
    float2 r = 1.0 + (0.278393 + (0.230389 + 0.078108 * (a * a)) * a) * a;
    r *= r;
    return sign(x) * (1.0 - 1.0 / (r * r));
}

// A rounded rectangle of half size `extent` at the origin, blurred by a Gaussian of deviation
// `sigma`: exact along x, four samples along y.
float shadowCoverage(float2 p, float2 extent, float radius, float sigma)
{
    float reach = kUiShadowReach * sigma;
    float low = clamp(-reach, p.y - extent.y, p.y + extent.y);
    float high = clamp(reach, p.y - extent.y, p.y + extent.y);
    float step = (high - low) / 4.0;
    float coverage = 0.0;
    for (uint i = 0; i < 4; ++i)
    {
        float y = low + step * (float(i) + 0.5);
        float corner = min(extent.y - radius - abs(p.y - y), 0.0);
        float halfWidth = extent.x - radius + sqrt(max(radius * radius - corner * corner, 0.0));
        float2 edges = errorFunction((p.x + float2(-halfWidth, halfWidth)) * (sqrt(0.5) / sigma));
        float weight = exp(-0.5 * y * y / (sigma * sigma)) / (sqrt(2.0 * 3.14159265) * sigma);
        coverage += (edges.y - edges.x) * 0.5 * weight * step;
    }
    return coverage;
}

float lineCoverage(float2 p, float2 from, float2 to, float width)
{
    float2 along = to - from;
    float t = saturate(dot(p - from, along) / max(dot(along, along), 1e-6));
    return saturate(0.5 + width * 0.5 - length(p - from - along * t)) * min(width, 1.0);
}

// Coverage of a glyph quad at `p`, before clipping: the mean of four samples a half pixel apart, as
// one distance overestimates strokes thinner than a pixel. The quad ends at texel centers, so
// filtering never reads a neighboring glyph.
float glyphCoverage(UiQuad quad, uint kind, float2 p, float luminance)
{
    Texture2D page = gSampledTextures[NonUniformResourceIndex(quad.texture)];
    SamplerState sampler = gSamplers[gParams.sampler];
    uint2 pageSize;
    page.GetDimensions(pageSize.x, pageSize.y);
    float2 scale = (quad.uv1 - quad.uv0) / quad.size;
    float range = kUiGlyphRange / (scale.x * float(pageSize.x)); // In framebuffer pixels.
    float a = 0.0;
    for (uint i = 0; i < 4; ++i)
    {
        float2 offset = float2(i & 1, i >> 1) * 0.5 - 0.25;
        float2 uv = quad.uv0 + clamp(p + offset - quad.position, float2(0.0), quad.size) * scale;
        float4 field = page.SampleLevel(sampler, uv, 0.0);
        float median = max(min(field.r, field.g), min(max(field.r, field.g), field.b));
        float distance = ((kind == kUiSdf ? field.a : median) - 0.5) * range + (kind == kUiSdf ? quad.param : 0.0);
        a += saturate(distance * 2.0 + 0.5) * 0.25; // An edge ramp half a pixel wide.
    }
    if (kind == kUiSdf)
    {
        return a;
    }
    // Dark text gains and light text loses coverage, which gives linear blending the stem weight of
    // blending encoded values (docs/ui.md §2.2).
    return lerp(1.0 - pow(1.0 - a, kUiTextGamma), pow(a, kUiTextGamma), luminance);
}

// Encoded color of a gradient at `p`; `color` is the one at the top left.
float3 gradientColor(UiQuad quad, float3 color, float2 p)
{
    uint3 corners = uint3(uint2(quad.uv0), uint(quad.uv1.x));
    float3 other[3];
    for (uint i = 0; i < 3; ++i)
    {
        other[i] = float3((corners[i] >> uint3(16, 8, 0)) & 0xFFu) / 255.0;
    }
    float2 t = saturate((p - quad.position) / quad.size);
    return lerp(lerp(color, other[0], t.x), lerp(other[1], other[2], t.x), t.y);
}

[shader("fragment")]
float4 uiFragmentMain(VertexOut input) : SV_Target0
{
    UiQuad quad = gParams.quads[input.quad];
    UiClip clip = gParams.clips[quad.kindClip >> 8];
    float2 p = input.position.xy;
    float4 color = float4((quad.color >> uint4(24, 16, 8, 0)) & 0xFFu) / 255.0;
    uint kind = quad.kindClip & 0xFFu;
    if (kind == kUiGradient)
    {
        color.rgb = gradientColor(quad, color.rgb, p);
    }
    color.rgb = srgbDecode(color.rgb);
    float coverage;
    if (kind == kUiRounded || kind == kUiGradient)
    {
        bool filled = kind == kUiGradient || quad.param <= 0.0;
        float2 extent = quad.size * 0.5;
        float radius = min(kind == kUiGradient ? quad.param : quad.uv0.x, min(extent.x, extent.y));
        float distance = roundedBoxDistance(p - quad.position - extent, extent, radius);
        coverage = saturate(0.5 - distance);
        if (!filled)
        {
            coverage -= saturate(0.5 - distance - quad.param);
        }
        coverage *= boxCoverage(p, clip.min, clip.max);
    }
    else if (kind == kUiShadow)
    {
        float2 extent = quad.size * 0.5 - kUiShadowReach * quad.uv0.y;
        float2 center = quad.position + quad.size * 0.5;
        coverage = shadowCoverage(p - center, extent, min(quad.uv0.x, min(extent.x, extent.y)), quad.uv0.y);
        coverage *= boxCoverage(p, clip.min, clip.max);
    }
    else if (kind == kUiLine)
    {
        coverage = lineCoverage(p, quad.uv0, quad.uv1, quad.param) * boxCoverage(p, clip.min, clip.max);
    }
    else if (kind == kUiMsdf || kind == kUiSdf)
    {
        float luminance = dot(color.rgb, float3(0.2126, 0.7152, 0.0722));
        coverage = glyphCoverage(quad, kind, p, luminance) * boxCoverage(p, clip.min, clip.max);
    }
    else
    {
        coverage = boxCoverage(p, max(quad.position, clip.min), min(quad.position + quad.size, clip.max));
    }
    if (kind == kUiImage)
    {
        float2 scale = (quad.uv1 - quad.uv0) / quad.size;
        float2 uv = quad.uv0 + clamp(p - quad.position, float2(0.0), quad.size) * scale;
        color *= gSampledTextures[NonUniformResourceIndex(quad.texture)].SampleGrad(
            gSamplers[gParams.sampler], uv, float2(scale.x, 0.0), float2(0.0, scale.y));
    }
    float alpha = color.a * coverage;
    return float4(color.rgb * alpha, alpha);
}
