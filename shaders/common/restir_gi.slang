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
// M4b: one neighbor (two cost 0.73 ms more on A4: each needs a visibility ray for the canonical
// sample's pairwise MIS); pairwise MIS stays unbiased for any count.
static const uint kGiSpatialNeighbors = 1;
static const float kGiSpatialRadius = 24.0;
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

// Probability that a GI ray leaves `r` through its back, in proportion to the diffuse
// transmission it carries (§3.1).
float diffuseTransmissionShare(BsdfLobes b)
{
    float back = luminance(b.diffuseTransmission);
    float front = luminance(b.diffuse);
    return back > 0.0 ? back / (back + front) : 0.0;
}

// cos(phi) / d^2 of the sample seen from `r`: the solid angle per unit area at the hit.
float geometryTerm(GiReservoir s, DiReceiver r)
{
    float3 toReceiver = r.position - s.position;
    float d2 = dot(toReceiver, toReceiver);
    if (d2 <= 1e-8)
    {
        return 0.0;
    }
    return max(dot(unpackOctahedral(s.normal), toReceiver), 0.0) * rsqrt(d2) / d2;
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

float giTarget(GiReservoir s, DiReceiver r)
{
    BsdfValue v = evaluateGi(s, r);
    return luminance(v.diffuse + v.specular);
}

// The reconnection Jacobian from `from` to `to`, accepted within [1/10, 10] (§5.2).
bool jacobianInRange(GiReservoir s, DiReceiver from, DiReceiver to)
{
    float source = geometryTerm(s, from);
    float target = geometryTerm(s, to);
    return source > 0.0 && target <= kGiMaxJacobian * source && target * kGiMaxJacobian >= source;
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
        if (!(w > 0.0))
        {
            return;
        }
        weightSum += w;
        if (u * weightSum >= w)
        {
            return;
        }
        float c = reservoir.confidence;
        reservoir = s;
        reservoir.confidence = c;
        target = targetValue;
    }

    GiReservoir finish()
    {
        GiReservoir r = reservoir;
        r.weight = target > 0.0 ? weightSum / target : 0.0;
        if (!(r.weight > 0.0) || isinf(r.weight))
        {
            float c = r.confidence;
            r = emptyGiReservoir();
            r.confidence = c;
        }
        return r;
    }
};
