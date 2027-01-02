// SPDX-License-Identifier: Apache-2.0
// Smooth, clear glass alone, for the kernels that leave all other extended materials to the full ones
// (common/ray_queue.slang): the delta interface of bsdf.slang without the registers of its other lobes.

import "kagami/shader_lib/scene.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/geometry.slang";
import "common/material.slang";
import "common/microfacet.slang";
import "common/path.slang";
import "common/random.slang";
import "common/ray_queue.slang";
import "common/trace.slang";

enum Kind
{
    Opaque,
    Glass,
    Other,
}

struct Glass
{
    float3 normal;
    float transmission;
    float3 tint;
    float ior;
    bool filled; // A volume, no thin wall.
};

// What `s` is, as far as this kernel goes, and the interface of glass.
Kind kindOf(FrameConstants* frame, Surface s, out Glass glass)
{
    glass = {};
    MaterialRecord m = frame.materials[s.material];
    if ((m.flags & kMaterialAlphaModeMask) == kAlphaModeBlend)
    {
        return Kind.Other;
    }
    if ((m.flags & kMaterialExtension) == 0)
    {
        return Kind.Opaque;
    }
    MaterialExtension e = frame.materialExtensions[s.material];
    float4 roughMetal = m.metalRoughTexture != 0 ? sampleTexture(m.metalRoughTexture, m.sampler, s, 0.0) : float4(1.0);
    float metallic = m.metallic * roughMetal.b;
    float transmission = e.transmission;
    if (e.transmissionTexture != 0)
    {
        transmission *= sampleTexture(e.transmissionTexture, m.sampler, s, 0.0).r;
    }
    if (!(transmission > 0.0) || metallic > 0.0 || m.roughness * roughMetal.g >= kMirrorRoughness ||
        e.clearcoat > 0.0 || any(e.sheenColor > 0.0) || e.iridescence > 0.0 || e.diffuseTransmission > 0.0 ||
        e.waveSlope > 0.0 || e.thicknessTexture != 0 || frame.decalCount > 0)
    {
        return Kind.Other;
    }
    float3 baseColor = m.baseColorFactor.rgb;
    if (m.baseColorTexture != 0)
    {
        baseColor *= sampleTexture(m.baseColorTexture, m.sampler, s, 0.0).rgb;
    }
    glass.normal = mappedNormal(s, m.normalTexture, m.sampler, m.normalScale, 0.0);
    glass.tint = max(rec709ToRec2020(baseColor), float3(0.0));
    glass.transmission = transmission;
    glass.ior = e.ior;
    glass.filled = e.thickness > 0.0;
    return Kind.Glass;
}

float3 absorbed(FrameConstants* frame, uint material, float distance)
{
    MaterialExtension e = frame.materialExtensions[material];
    return e.attenuationDistance > 0.0
               ? pow(saturate(rec709ToRec2020(e.attenuationColor)), float3(distance / e.attenuationDistance))
               : float3(1.0);
}

struct Path
{
    float3 origin;
    float3 direction;
    float3 throughput;
    bool filled;     // Inside of `volume`.
    uint volume;     // A material.
};

// Goes through the interface at `s`, or back off it where nothing gets through. `pick`: 1 follows the refracted light
// at its share, a uniform number either at random.
void cross(Surface s, Glass glass, inout Path path, float pick)
{
    float3 v = -path.direction;
    float3 n = dot(glass.normal, v) > kBsdfMinCos ? glass.normal : s.geometricNormal;
    bool inside = glass.filled && !s.frontFace;
    float eta = inside ? 1.0 / glass.ior : glass.ior;
    float fresnel = fresnelDielectric(saturate(dot(n, v)), eta);
    bool through = fresnel < 0.99999 && pick >= fresnel;
    path.direction = !through ? reflect(-v, n) : glass.filled ? refract(-v, n, 1.0 / eta) : -v;
    path.throughput *= glass.transmission;
    if (through)
    {
        path.throughput *= glass.tint * (pick >= 1.0 ? 1.0 - fresnel : 1.0);
        path.filled = s.frontFace && glass.filled;
        path.volume = s.material;
    }
    bool behind = dot(path.direction, s.geometricNormal) < 0.0;
    path.origin = offsetRayOrigin(s.position, behind ? -s.geometricNormal : s.geometricNormal, s.vertexScale);
}

Surface surfaceAt(FrameConstants* frame, TraceHit hit, float3 direction)
{
    InstanceRecord record = frame.instances[hit.instance];
    float2 b = hit.barycentrics;
    return interpolateSurface(frame, hit.instance,
                              primitiveIndices(frame.meshes[record.mesh], record.blasLod, hit.primitive),
                              float3(1.0 - b.x - b.y, b.x, b.y), direction);
}

static const uint kThroughInterfaces = 4;

struct Passed
{
    bool opaque;      // The path ends on a surface, `x`.
    PathVertex x;
    float3 light;     // kMirror: of what shines along the way, `x` included.
    bool hit;         // The first thing it met, `surface` of `instance`.
    Surface surface;
    uint instance;
};

// What `path` ends on behind the smooth glass on its way: as one path of many, or with `kMirror` as the image in a
// mirror, which has no noise. Tier.Quick looks at the first surface alone, and leaves glass to Tier.Shade and other
// extended materials to Tier.Full; behind glass those count as plain ones.
Tier traceThrough<let kTier : Tier, let kMirror : bool>(FrameConstants* frame, inout Path path, float lod,
                                                       inout Random random, out Passed passed)
{
    passed = {};
    passed.instance = kInvalidInstance;
    [loop]
    for (uint i = 0; i <= kThroughInterfaces; ++i)
    {
        bool last = i == kThroughInterfaces;
        TraceHit hit;
        bool found = traceClosest(frame, rayFrom(path.origin, path.direction),
                                  last ? kRayMaskAll & ~kTlasMaskTransmissive : kRayMaskAll, lod, hit);
        Surface s = {};
        Glass glass = {};
        Kind kind = Kind.Opaque;
        if (found)
        {
            s = surfaceAt(frame, hit, path.direction);
            kind = kindOf(frame, s, glass);
        }
        if (i == 0)
        {
            if (kind == Kind.Other || (kTier == Tier.Quick && kind == Kind.Glass))
            {
                return kind == Kind.Other ? Tier.Full : Tier.Shade;
            }
            passed.hit = found;
            passed.surface = s;
            passed.instance = found ? hit.instance : kInvalidInstance;
        }
        bool end = kTier == Tier.Quick || last || kind != Kind.Glass;
        passed.opaque = found && end;
        passed.x.distance = hit.distance;
        if (passed.opaque)
        {
            path.throughput *= path.filled ? absorbed(frame, path.volume, hit.distance) : float3(1.0);
            passed.x = vertexAt(frame, hit, path.direction, lod);
        }
        if (kMirror)
        {
            passed.light +=
                path.throughput * mirrorEmission(frame, path.origin, path.direction, found, passed.x, 0.0);
        }
        if (end)
        {
            break;
        }
        path.throughput *= glass.filled && !s.frontFace ? absorbed(frame, s.material, hit.distance) : float3(1.0);
        if (kMirror && i == 0)
        {
            float3 n = dot(glass.normal, path.direction) < 0.0 ? glass.normal : s.geometricNormal;
            float f = fresnelDielectric(saturate(-dot(n, path.direction)), glass.ior);
            passed.light += (glass.filled ? f : 2.0 * f / (1.0 + f)) *
                            reflectedByGlass(frame, s.position, n, path.direction, s.vertexScale, lod, random);
        }
        cross(s, glass, path, kMirror ? 1.0 : random.next());
    }
    return kTier;
}
