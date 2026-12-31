// SPDX-License-Identifier: Apache-2.0
// Shared by the indirect-light passes (docs/rendering.md §5.2, §5.3): which lobes GI shades and how
// its rays are split between them, and the cells and samples of the sparse GI rates (§5.2.1).

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/path.slang";
import "common/restir_di.slang";

// Cap on the radiance of a GI hit, per channel in nits: about 30 times a white surface in direct
// sun. It is the range of packGiRadiance.
static const float kGiRadianceScale = 16.0;
static const float kGiMaxRadiance = kGiRadianceScale * 65408.0; // RGB9E5 ends at (2^9 - 1) / 2^9 * 2^16.

// RGB9E5 of rgb / kGiRadianceScale.
uint packGiRadiance(float3 rgb)
{
    float3 c = clamp(rgb, 0.0, kGiMaxRadiance) / kGiRadianceScale;
    float largest = max(c.r, max(c.g, c.b));
    int exponent = max(-16, int(floor(log2(max(largest, 1e-30))))) + 1 + 15;
    float scale = exp2(float(exponent - 15 - 9));
    if (uint(floor(largest / scale + 0.5)) == 512)
    {
        scale *= 2.0;
        exponent += 1;
    }
    uint3 m = uint3(floor(c / scale + 0.5));
    return m.r | (m.g << 9) | (m.b << 18) | (uint(exponent) << 27);
}

float3 unpackGiRadiance(uint v)
{
    float scale = exp2(float(int(v >> 27) - 15 - 9));
    return float3(v & 0x1FF, (v >> 9) & 0x1FF, (v >> 18) & 0x1FF) * (scale * kGiRadianceScale);
}

// Beside a lighting grid few GI rays are traced, and all light of a metal is a reflection: up to this roughness
// it keeps a ray of its own per lit pixel.
static const float kMetalTraceMaxRoughness = 0.6;
static const float kMetalTraceDiffuse = 0.1; // Of its specular albedo: the most that a metal's diffuse one may be.

// The roughness below which a lobe of `lobes` is spec_trace's.
float specTraceLimit(FrameConstants* frame, BsdfLobes lobes)
{
    bool metal = (frame.flags & kFrameLightingGrid) != 0 &&
                 luminance(lobes.diffuse + lobes.diffuseTransmission) < kMetalTraceDiffuse * luminance(lobes.f0);
    return metal ? kMetalTraceMaxRoughness : kSpecTraceMaxRoughness;
}

// Whether `r` has no specular lobe smooth enough for spec_trace, so the whole of its indirect
// specular is shaded from the GI sample (§5.3).
bool roughSpecular(FrameConstants* frame, DiReceiver r)
{
    float limit = specTraceLimit(frame, r.lobes);
    bool smoothCoat = r.lobes.coat > 0.0 && r.lobes.coatRoughness < limit;
    return baseRoughness(r.lobes) >= limit && !smoothCoat;
}

// The lobes GI shades at `r`: the diffuse, the sheen and every specular lobe too rough for
// spec_trace (§5.3).
BsdfLobes indirectLobes(FrameConstants* frame, DiReceiver r)
{
    return routeSpecular(r.lobes, specTraceLimit(frame, r.lobes), 2.0, true);
}

// The share of gi_trace's initial samples drawn from the base GGX lobe of `gi`: its albedo against
// the diffuse and sheen lobes. Cosine directions rarely land in a glossy lobe.
float glossyShare(DiReceiver r, BsdfLobes gi)
{
    float nv = dot(r.material.normal, r.v);
    if (gi.baseSpecularOn <= 0.0 || nv <= kBsdfMinCos)
    {
        return 0.0;
    }
    float glossy = luminance(baseSpecularAlbedo(gi, nv));
    float rest = luminance(diffuseAlbedo(gi) + sheenAlbedo(gi, nv));
    return glossy > 0.0 ? glossy / (glossy + rest) : 0.0;
}

// cos(phi) / d^2 of the hit at `position` with normal `n`, seen from `receiver`: the solid angle per
// unit area at the hit.
float geometryTerm(float3 position, float3 n, float3 receiver)
{
    float3 toReceiver = receiver - position;
    float d2 = dot(toReceiver, toReceiver);
    if (d2 <= 1e-8)
    {
        return 0.0;
    }
    return max(dot(n, toReceiver), 0.0) * rsqrt(d2) / d2;
}

// --- Sparse sampling (§5.2.1) ---

// Cells of `block` pixels that cover `extent`; each holds one GI receiver per frame.
uint2 sparseCells(uint2 extent, uint2 block)
{
    return (extent + block - 1u) / block;
}

// The pixel of `cell` that is its GI receiver at `phase`. A 2 x 1 block alternates its column per
// row and frame (a checkerboard); a 2 x 2 block visits its four pixels in Bayer order, offset per
// cell so that adjacent cells pick different pixels. Clamped into `extent` at its far edges.
uint2 sparsePixel(uint2 cell, uint2 block, uint phase, uint2 extent)
{
    uint2 offset;
    if (block.y == 1u)
    {
        offset = uint2((phase + cell.y) & 1u, 0u);
    }
    else
    {
        uint k = (phase + (cell.x & 1u) + 2u * (cell.y & 1u)) & 3u;
        offset = uint2((k ^ (k >> 1u)) & 1u, k & 1u);
    }
    return min(cell * block + offset, extent - 1u);
}
