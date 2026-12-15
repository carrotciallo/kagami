// SPDX-License-Identifier: Apache-2.0
// ReSTIR GI (docs/rendering.md §5.2, Ouyang et al. 2021) in the GRIS formulation. A sample is a
// reconnection vertex: a hit point with its normal and the radiance it sends back. Contribution
// weights are kept in the area measure at the hit, which every receiver shares, so reuse needs no
// shift of the sample; the receiver-dependent geometry term G = cos(phi) / d^2 lives in the target
// function instead, and the ratio of the two receivers' G (the reconnection Jacobian) is bounded.

import "kagami/shader_lib/scene.slang";
import "kagami/shader_lib/passes.slang";
import "common/bsdf.slang";
import "common/color.slang";
import "common/path.slang";
import "common/restir_di.slang";
import "common/sampling.slang";

static const float kGiMaxConfidence = 30.0;
// Temporal history cap where every initial sample is a glossy one (#168): the glossy target moves
// with the view, and an old sample confident against a one-sample current reservoir turns each
// swing of the target ratio into a firefly.
static const float kGiGlossyMaxConfidence = 1.0;
// M4b: one neighbor (two cost 0.73 ms more on A4: each needs a visibility ray for the canonical
// sample's pairwise MIS); pairwise MIS stays unbiased for any count.
static const uint kGiSpatialNeighbors = 1;
static const float kGiSpatialRadius = 24.0;
// Full-rate disk samples drawn until one passes the similarity test (#184, §5.2): along a crease
// the other surface fills half the disk. Neighbor choice depends only on geometry, so MIS holds.
static const uint kGiSpatialTries = 4;
static const float kGiMaxJacobian = 10.0;

// --- RGB9E5 ---

uint packRgb9e5(float3 rgb)
{
    const float maxValue = 65408.0; // (2^9 - 1) / 2^9 * 2^16
    float3 c = clamp(rgb, 0.0, maxValue);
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

float3 unpackRgb9e5(uint v)
{
    float scale = exp2(float(int(v >> 27) - 15 - 9));
    return float3(v & 0x1FF, (v >> 9) & 0x1FF, (v >> 18) & 0x1FF) * scale;
}

// --- Reservoirs ---

GiReservoir emptyGiReservoir()
{
    GiReservoir r;
    r.position = float3(0.0);
    r.normal = 0;
    r.radiance = 0;
    r.weight = 0.0;
    r.confidence = 0.0;
    return r;
}

// Whether `r` has no specular lobe smooth enough for spec_trace, so the whole of its indirect
// specular is shaded from the GI sample (§5.3).
bool roughSpecular(DiReceiver r)
{
    bool smoothCoat = r.lobes.coat > 0.0 && r.lobes.coatRoughness < kSpecTraceMaxRoughness;
    return baseRoughness(r.lobes) >= kSpecTraceMaxRoughness && !smoothCoat;
}

// The lobes GI shades at `r`: the diffuse, the sheen and every specular lobe too rough for
// spec_trace (§5.3).
BsdfLobes indirectLobes(DiReceiver r)
{
    return routeSpecular(r.lobes, kSpecTraceMaxRoughness, 2.0, true);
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

// cos(phi) / d^2 of the sample seen from a receiver at `position`: the solid angle per unit area
// at the hit.
float geometryTermAt(GiReservoir s, float3 position)
{
    float3 toReceiver = position - s.position;
    float d2 = dot(toReceiver, toReceiver);
    if (d2 <= 1e-8)
    {
        return 0.0;
    }
    return max(dot(unpackOctahedral(s.normal), toReceiver), 0.0) * rsqrt(d2) / d2;
}

float geometryTerm(GiReservoir s, DiReceiver r)
{
    return geometryTermAt(s, r.position);
}

// Reflected radiance of the sample at `r` per unit area at the hit, without visibility.
BsdfValue evaluateGi(GiReservoir s, DiReceiver r)
{
    BsdfValue v;
    v.diffuse = float3(0.0);
    v.specular = float3(0.0);
    if (!r.valid)
    {
        return v;
    }
    float3 l = normalize(s.position - r.position);
    if (dot(l, r.geometric) <= 0.0 && !transmitsDiffuse(r.lobes))
    {
        return v;
    }
    BsdfValue f = evaluateLobes(indirectLobes(r), r.material.normal, r.v, l);
    float3 radiance = unpackRgb9e5(s.radiance) * geometryTerm(s, r);
    v.diffuse = f.diffuse * radiance;
    v.specular = f.specular * radiance;
    return v;
}

// --- Environment misses ---

// A GI ray that left the scene: its direction and the environment radiance over its pdf
// (`incident` is 0 when the ray hit something).
struct GiMissSample
{
    float3 direction;
    float3 incident;
};

GiMissSample noMiss()
{
    GiMissSample m;
    m.direction = float3(0.0, 0.0, 1.0);
    m.incident = float3(0.0);
    return m;
}

// The miss reflected at `r`. Its direction was sampled at `r` or, after sparse sampling, at a
// nearby receiver, whose caller applies evaluateGi's hemisphere test first.
BsdfValue evaluateMiss(GiMissSample m, DiReceiver r)
{
    BsdfValue v;
    v.diffuse = float3(0.0);
    v.specular = float3(0.0);
    if (all(m.incident <= 0.0))
    {
        return v;
    }
    BsdfValue f = evaluateLobes(indirectLobes(r), r.material.normal, r.v, m.direction);
    v.diffuse = f.diffuse * m.incident;
    v.specular = f.specular * m.incident;
    return v;
}

GiMiss packMiss(GiMissSample m)
{
    GiMiss p;
    p.direction = packOctahedral(m.direction);
    p.radiance = all(m.incident <= 0.0) ? 0u : packRgb9e5(m.incident);
    return p;
}

GiMissSample unpackMiss(GiMiss p)
{
    GiMissSample m;
    m.direction = unpackOctahedral(p.direction);
    m.incident = unpackRgb9e5(p.radiance);
    return m;
}

float giTarget(GiReservoir s, DiReceiver r)
{
    BsdfValue v = evaluateGi(s, r);
    return luminance(v.diffuse + v.specular);
}

// The reconnection Jacobian from a receiver at `from` to one at `to`, accepted within [1/10, 10]
// (§5.2).
bool jacobianInRangeAt(GiReservoir s, float3 from, float3 to)
{
    float source = geometryTermAt(s, from);
    float target = geometryTermAt(s, to);
    return source > 0.0 && target <= kGiMaxJacobian * source && target * kGiMaxJacobian >= source;
}

bool jacobianInRange(GiReservoir s, DiReceiver from, DiReceiver to)
{
    return jacobianInRangeAt(s, from.position, to.position);
}

struct GiStream
{
    GiReservoir reservoir;
    float weightSum;
    float target;

    __init()
    {
        reservoir = emptyGiReservoir();
        weightSum = 0.0;
        target = 0.0;
    }

    [mutating]
    void add(GiReservoir s, float w, float targetValue, float confidence, float u)
    {
        reservoir.confidence += confidence;
        bool take = streamWeight(weightSum, w, u);
        s.confidence = reservoir.confidence;
        reservoir = select(take, s, reservoir);
        target = select(take, targetValue, target);
    }

    GiReservoir finish()
    {
        GiReservoir r = reservoir;
        r.weight = target > 0.0 ? weightSum / target : 0.0;
        GiReservoir empty = emptyGiReservoir();
        empty.confidence = r.confidence;
        return select(r.weight > 0.0 && !isinf(r.weight), r, empty);
    }
};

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
