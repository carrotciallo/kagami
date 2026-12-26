// SPDX-License-Identifier: Apache-2.0
// Particles of the translucent pass (docs/rendering.md §9.3): camera-facing billboards, one mesh
// shader thread per particle, back to front in record order (primitive order is blend order).
// - Lighting is per particle, at its center, as a two-sided diffuse card (f = albedo / 2π on
//   either side, so a uniform environment L returns albedo * L): RIS direct light as §9.1 and
//   cosine-sampled indirect rays that end in the radiance cache. No reflection ray.
// - Fragments fade over kSoftFadeDistance of distance to the opaque surface behind (soft
//   particles) and write premultiplied exposed radiance plus their opacity as the reactive mask.

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/color.slang";
import "common/emitters.slang";
import "common/geometry.slang";
import "common/lights.slang";
import "common/mirror_lights.slang";
import "common/path.slang";
import "common/random.slang";
import "common/sampling.slang";
import "common/trace.slang";

[[vk::push_constant]] ConstantBuffer<ParticleParams> gParams;

static const float kSoftFadeDistance = 0.2;
// Per particle: a whole billboard shares one estimate, so its noise reads as flicker that the
// reactive mask keeps TAAU from averaging. Particles are few; the rays are cheap.
static const uint kLightEstimates = 4;
static const uint kRisCandidates = 4;
static const uint kIndirectRays = 4;
static const float kInvTwoPi = 0.15915494;

struct VertexOut
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;       // [-1, 1] across the billboard.
    float distance : TEXCOORD1;  // Camera distance.
    nointerpolation float3 albedo : TEXCOORD2;
    nointerpolation float3 light : TEXCOORD3; // Diffuse-card light per unit albedo, nits.
    nointerpolation float3 emission : TEXCOORD4;
    nointerpolation float alpha : TEXCOORD5;
    nointerpolation uint texture : TEXCOORD6;
};

struct ParticleOut
{
    float4 color : SV_Target0; // Premultiplied, exposed.
    float reactive : SV_Target1;
};

// A camera-relative point on the view ray through `ndc`.
float3 unproject(FrameConstants* frame, float2 ndc)
{
    float4 p = mul(frame.inverseViewProjection, float4(ndc, 0.5, 1.0));
    return p.xyz / p.w;
}

// One RIS estimate (§4.3) of the light the card at `p` with normal `n` sends to the camera per
// unit albedo: kRisCandidates emitter samples, one kept in proportion to its unshadowed
// contribution and traced with one shadow ray. Both faces receive light.
float3 risDirect(FrameConstants* frame, float3 p, float3 n, inout Random random)
{
    float3 kept = float3(0.0);
    float3 keptDirection = float3(0.0);
    float keptDistance = 0.0;
    uint keptMirrors = kNoMirrorLight;
    float wSum = 0.0;
    for (uint i = 0; i < kRisCandidates; ++i)
    {
        uint kind;
        LightSample ls = sampleEmitters(frame, p, float3(random.next(), random.next2()), kind);
        if (!ls.valid)
        {
            continue;
        }
        float3 contribution = ls.value * (abs(dot(n, ls.direction)) * kInvTwoPi);
        float w = luminance(contribution);
        if (!(w > 0.0) || !isfinite(w))
        {
            continue;
        }
        wSum += w;
        if (random.next() * wSum < w)
        {
            kept = contribution / w;
            keptDirection = ls.direction;
            keptDistance = ls.distance;
            keptMirrors = ls.mirrorLight;
        }
    }
    if (!(wSum > 0.0))
    {
        return float3(0.0);
    }
    return kept * (wSum / float(kRisCandidates)) *
           shadowTransmittance(frame, p, keptDirection, keptDistance, keptMirrors);
}

// One indirect estimate: a cosine-distributed ray from a random face, whose pdf cancels the card's
// BSDF and cosine to exactly the radiance it returns.
float3 indirect(FrameConstants* frame, float3 p, float3 n, inout Random random)
{
    float3 side = random.next() < 0.5 ? n : -n;
    float3 direction = sampleCosineHemisphere(side, random.next2());
    PathVertex y;
    if (!traceVertex(frame, p, direction, 0.0, kRayMaskAll, y))
    {
        return missRadiance(frame, direction);
    }
    return vertexDirect(frame, y, random, continuationSpecularShare(y)) +
           vertexIndirect(frame, y, 0.0, 0.0, random, true);
}

float3 particleLight(FrameConstants* frame, float3 p, float3 n, uint index)
{
    Random random = Random(uint2(index, 0), frame.frameIndex, kRandomParticles);
    float3 light = float3(0.0);
    if (directLightingOn(frame))
    {
        for (uint i = 0; i < kLightEstimates; ++i)
        {
            light += risDirect(frame, p, n, random);
        }
        light /= float(kLightEstimates);
    }
    if ((frame.flags & kFrameIndirectLighting) != 0)
    {
        float3 sum = float3(0.0);
        for (uint i = 0; i < kIndirectRays; ++i)
        {
            sum += indirect(frame, p, n, random);
        }
        light += sum / float(kIndirectRays);
    }
    return all(isfinite(light)) ? light : float3(0.0);
}

[shader("mesh")]
[numthreads(kParticlesPerGroup, 1, 1)]
[outputtopology("triangle")]
void particleMeshMain(uint3 group : SV_GroupID, uint lane : SV_GroupIndex,
                      out vertices VertexOut vertices[kParticlesPerGroup * 4],
                      out indices uint3 triangles[kParticlesPerGroup * 2])
{
    FrameConstants* frame = gParams.frame;
    uint first = group.x * kParticlesPerGroup;
    uint count = min(kParticlesPerGroup, gParams.count - first);
    SetMeshOutputCounts(count * 4, count * 2);
    if (lane >= count)
    {
        return;
    }
    uint index = first + lane;
    ParticleRecord particle = gParams.particles[index];
    // The camera basis from two view rays: NDC x is the camera's right whatever the jitter.
    float3 center = unproject(frame, float2(0.0));
    float3 forward = orthographic(frame) ? -frame.eye.xyz : normalize(center);
    float3 right = normalize(unproject(frame, float2(1.0, 0.0)) - center);
    float3 up = cross(-forward, right);
    float c = cos(particle.rotation);
    float s = sin(particle.rotation);
    float3 axisU = (c * right + s * up) * (0.5 * particle.size);
    float3 axisV = (c * up - s * right) * (0.5 * particle.size);

    float3 n = dot(particle.position, particle.position) > 0.0 ? directionToViewer(frame, particle.position) : -forward;
    float3 light = particleLight(frame, particle.position, n, index);
    static const float2 kCorners[4] = { float2(-1.0, -1.0), float2(1.0, -1.0), float2(-1.0, 1.0), float2(1.0, 1.0) };
    for (uint k = 0; k < 4; ++k)
    {
        float2 uv = kCorners[k];
        float3 p = particle.position + uv.x * axisU + uv.y * axisV;
        VertexOut v;
        v.position = mul(frame.viewProjection, float4(p, 1.0));
        v.uv = uv;
        v.distance = viewDistance(frame, p);
        v.albedo = particle.color.rgb;
        v.light = light;
        v.emission = particle.emission;
        v.alpha = particle.color.a;
        v.texture = particle.texture;
        vertices[lane * 4 + k] = v;
    }
    uint base = lane * 4;
    triangles[lane * 2] = uint3(base, base + 1, base + 2);
    triangles[lane * 2 + 1] = uint3(base + 2, base + 1, base + 3);
}

[shader("fragment")]
ParticleOut particleFragmentMain(VertexOut vertex)
{
    FrameConstants* frame = gParams.frame;
    float4 texel;
    if (vertex.texture != 0)
    {
        // Texture v runs down the image; billboard v runs up the screen.
        float2 uv = float2(0.5 + 0.5 * vertex.uv.x, 0.5 - 0.5 * vertex.uv.y);
        float4 srgb = gSampledTextures[NonUniformResourceIndex(vertex.texture)].Sample(gSamplers[frame.linearSampler], uv);
        texel = float4(rec709ToRec2020(srgb.rgb), srgb.a);
    }
    else
    {
        float edge = saturate(1.0 - dot(vertex.uv, vertex.uv));
        texel = float4(1.0, 1.0, 1.0, edge * edge);
    }
    float4 behind = gStorageTextures[gParams.gbufferPosition][uint2(vertex.position.xy)];
    float fade = behind.w > 0.0 ? saturate((behind.w - vertex.distance) / kSoftFadeDistance) : 1.0;
    float alpha = saturate(vertex.alpha * texel.a * fade);
    float3 radiance = texel.rgb * (vertex.albedo * vertex.light + vertex.emission);
    ParticleOut result;
    result.color = float4(radiance * (alpha * frame.exposure), alpha);
    result.reactive = alpha;
    return result;
}
