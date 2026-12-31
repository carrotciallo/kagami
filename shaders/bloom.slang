// SPDX-License-Identifier: Apache-2.0
// Bloom and lens-flare ghosts (docs/rendering.md §11): a kBloomLevels-level chain over the native
// linear radiance.
// bloomDownMain halves a level with a separable [1 3 3 1] / 8 tent (16 texels); bloomUpMain averages
// each level with the bilinear 2x upsample of the next smaller level's mean, so that all levels count
// the same; bloomCompositeMain upsamples the half-resolution mean and writes
// lerp(scene, bloom, intensity), which drtMain does itself where no other pass reads the result. Every filter's weights sum to 1 and every source texel spreads
// the same total weight, so the bloom image keeps the scene's mean radiance (up to the clamped
// borders) and the composite conserves energy. Level i + 1 is level i halved and rounded up, and
// every level stays on the exact 2x grid of the one above it (texel j covers texels 2j and 2j + 1):
// scaling by the extent ratio instead would shift odd-sized levels toward their center.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/passes.slang";
import "common/post.slang";

[[vk::push_constant]] ConstantBuffer<BloomParams> gParams;

[shader("compute")]
[numthreads(8, 8, 1)]
void bloomDownMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gParams.targetExtent))
    {
        return;
    }
    static const float kTent[4] = { 1.0, 3.0, 3.0, 1.0 };
    int2 origin = int2(id.xy) * 2 - 1;
    float3 sum = float3(0.0);
    for (int y = 0; y < 4; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            sum += kTent[x] * kTent[y] * loadClamped(gParams.source, origin + int2(x, y), gParams.sourceExtent).rgb;
        }
    }
    gStorageTextures[gParams.target][id.xy] = float4(sum / 64.0, 1.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void bloomUpMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gParams.targetExtent))
    {
        return;
    }
    float2 q = (float2(id.xy) + 0.5) * 0.5;
    float3 mean = lerp(gStorageTextures[gParams.added][id.xy].rgb,
                       bilinearClamped(gParams.source, q, gParams.sourceExtent).rgb, gParams.intensity);
    gStorageTextures[gParams.target][id.xy] = float4(mean, 1.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void bloomCompositeMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gParams.targetExtent))
    {
        return;
    }
    float4 scene = gStorageTextures[gParams.added][id.xy];
    gStorageTextures[gParams.target][id.xy] =
        float4(withBloom(scene.rgb, id.xy, gParams.source, gParams.sourceExtent, gParams.intensity), scene.a);
}

// Lens-flare ghosts: reflections between lens surfaces image the scene again, scaled by s through
// the optical axis (the native center; negative s flips it). Ghost k at native position p shows
// the scene at c + (p - c) / s_k, from level 1 (quarter resolution, already blurred); radiance
// divided by s_k^2 keeps each ghost's energy, which flareMain takes from the image with
// lerp(scene, ghosts, intensity). Light whose ghost lands off screen is lost, and so is light from
// the outer kGhostFade of each axis, which fades out: the ghosts that shrink the scene (|s| < 1)
// would otherwise show its frame as a hard-edged rectangle.
static const float kGhostScales[4] = { -2.0, -1.0, -0.5, 0.6 };
static const float kGhostFade = 0.1;

[shader("compute")]
[numthreads(8, 8, 1)]
void flareMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gParams.targetExtent))
    {
        return;
    }
    float2 extent = float2(gParams.targetExtent);
    float2 center = 0.5 * extent;
    float2 p = float2(id.xy) + 0.5;
    float3 ghosts = float3(0.0);
    for (int k = 0; k < 4; ++k)
    {
        float s = kGhostScales[k];
        float2 q = center + (p - center) / s;
        if (all(q >= 0.0) && all(q < extent))
        {
            float2 edge = smoothstep(0.0, kGhostFade, min(q, extent - q) / extent);
            ghosts += bilinearClamped(gParams.source, q * 0.25, gParams.sourceExtent).rgb * (edge.x * edge.y / (s * s));
        }
    }
    float4 scene = gStorageTextures[gParams.added][id.xy];
    gStorageTextures[gParams.target][id.xy] = float4(lerp(scene.rgb, 0.25 * ghosts, gParams.intensity), scene.a);
}

// Glare: the aperture-diffraction starburst of a bladed iris. Each straight blade edge diffracts
// light perpendicular to it, so N blades give N spike lines through every source when N is odd
// and N / 2 when N is even (opposite edges share a line). Each line is built at quarter resolution
// (bloom level 1) by a chain of glareStreakMain passes, Kawase-style: every pass blurs along the
// line with 2 * kGlareTaps + 1 taps whose spacing grows 4x per pass, weighted decay^|k|, so the
// chain approximates an exponential spike far longer than any single pass. Every pass normalizes
// its weights, so a line keeps the radiance it starts with (up to the borders); the last pass of
// each line adds it, scaled by 1 / lines, into the starburst, and glareCompositeMain lerps the
// scene towards it like bloom and flare.
[[vk::push_constant]] ConstantBuffer<GlareParams> gGlare;

static const int kGlareTaps = 3;

[shader("compute")]
[numthreads(8, 8, 1)]
void glareStreakMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gGlare.extent))
    {
        return;
    }
    float2 p = float2(id.xy) + 0.5;
    float3 sum = gStorageTextures[gGlare.source][id.xy].rgb;
    float weights = 1.0;
    float w = 1.0;
    for (int k = 1; k <= kGlareTaps; ++k)
    {
        w *= gGlare.decay;
        float2 step = gGlare.offset * float(k);
        sum += w * (bilinearClamped(gGlare.source, p + step, gGlare.extent).rgb +
                    bilinearClamped(gGlare.source, p - step, gGlare.extent).rgb);
        weights += 2.0 * w;
    }
    float3 streak = sum * (gGlare.scale / weights);
    if (gGlare.accumulate != 0)
    {
        streak += gStorageTextures[gGlare.target][id.xy].rgb;
    }
    gStorageTextures[gGlare.target][id.xy] = float4(streak, 1.0);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void glareCompositeMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gParams.targetExtent))
    {
        return;
    }
    float2 q = (float2(id.xy) + 0.5) * 0.25;
    float3 glare = bilinearClamped(gParams.source, q, gParams.sourceExtent).rgb;
    float4 scene = gStorageTextures[gParams.added][id.xy];
    gStorageTextures[gParams.target][id.xy] = float4(lerp(scene.rgb, glare, gParams.intensity), scene.a);
}
