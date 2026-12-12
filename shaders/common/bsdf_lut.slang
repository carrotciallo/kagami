// SPDX-License-Identifier: Apache-2.0
// Lookups into the BSDF compensation LUTs (docs/rendering.md §3.1), which bsdf_luts.slang writes
// once from common/bsdf.slang. Re-exported by common/bsdf.slang.

import "kagami/shader_lib/scene.slang";

// ---- Compensation LUTs (layout: scene.json kBsdfLut*) ----

// cos(theta_v) axis: cell centers. Roughness axis: endpoints included, so roughness 1 is
// tabulated exactly (its E_ss falls steeply there).
float lutCoord(float x)
{
    return clamp(x * float(kBsdfLutSize) - 0.5, 0.0, float(kBsdfLutSize - 1));
}

float lutRoughnessCoord(float roughness)
{
    return clamp(roughness * float(kBsdfLutSize - 1), 0.0, float(kBsdfLutSize - 1));
}

float lutRoughness(uint index)
{
    return float(index) / float(kBsdfLutSize - 1);
}

// Directional albedo split of a white GGX lobe: E_spec = A * F0 + B * F90.
float2 dfgLut(float* luts, float nv, float roughness)
{
    float x = lutCoord(nv);
    float y = lutRoughnessCoord(roughness);
    uint x0 = uint(x);
    uint y0 = uint(y);
    uint x1 = min(x0 + 1, kBsdfLutSize - 1);
    uint y1 = min(y0 + 1, kBsdfLutSize - 1);
    float fx = x - float(x0);
    float fy = y - float(y0);
    float2 v00 = float2(luts[2 * (y0 * kBsdfLutSize + x0)], luts[2 * (y0 * kBsdfLutSize + x0) + 1]);
    float2 v10 = float2(luts[2 * (y0 * kBsdfLutSize + x1)], luts[2 * (y0 * kBsdfLutSize + x1) + 1]);
    float2 v01 = float2(luts[2 * (y1 * kBsdfLutSize + x0)], luts[2 * (y1 * kBsdfLutSize + x0) + 1]);
    float2 v11 = float2(luts[2 * (y1 * kBsdfLutSize + x1)], luts[2 * (y1 * kBsdfLutSize + x1) + 1]);
    return lerp(lerp(v00, v10, fx), lerp(v01, v11, fx), fy);
}

uint transmissionLutIndex(uint exiting, uint iorIndex, uint roughness, uint nv)
{
    return kBsdfLutTransmissionOffset +
           ((exiting * kBsdfLutIorCount + iorIndex) * kBsdfLutSize + roughness) * kBsdfLutSize + nv;
}

float lutIor(uint index)
{
    return 1.0 + 2.0 * float(index) / float(kBsdfLutIorCount - 1);
}

// Directional albedo (reflection + transmission) of the single-scattering dielectric interface.
float transmissionLut(float* luts, float nv, float roughness, float ior, bool exiting)
{
    float x = lutCoord(nv);
    float y = lutRoughnessCoord(roughness);
    float z = clamp((ior - 1.0) * 0.5 * float(kBsdfLutIorCount - 1), 0.0, float(kBsdfLutIorCount - 1));
    uint3 p0 = uint3(float3(x, y, z));
    uint3 p1 = min(p0 + 1, uint3(kBsdfLutSize - 1, kBsdfLutSize - 1, kBsdfLutIorCount - 1));
    float3 f = float3(x, y, z) - float3(p0);
    uint e = exiting ? 1 : 0;
    float c000 = luts[transmissionLutIndex(e, p0.z, p0.y, p0.x)];
    float c100 = luts[transmissionLutIndex(e, p0.z, p0.y, p1.x)];
    float c010 = luts[transmissionLutIndex(e, p0.z, p1.y, p0.x)];
    float c110 = luts[transmissionLutIndex(e, p0.z, p1.y, p1.x)];
    float c001 = luts[transmissionLutIndex(e, p1.z, p0.y, p0.x)];
    float c101 = luts[transmissionLutIndex(e, p1.z, p0.y, p1.x)];
    float c011 = luts[transmissionLutIndex(e, p1.z, p1.y, p0.x)];
    float c111 = luts[transmissionLutIndex(e, p1.z, p1.y, p1.x)];
    float c0 = lerp(lerp(c000, c100, f.x), lerp(c010, c110, f.x), f.y);
    float c1 = lerp(lerp(c001, c101, f.x), lerp(c011, c111, f.x), f.y);
    return max(lerp(c0, c1, f.z), 1e-3);
}

// Directional albedo of a white Charlie sheen layer.
float sheenLut(float* luts, float nv, float roughness)
{
    float x = lutCoord(nv);
    float y = lutRoughnessCoord(roughness);
    uint x0 = uint(x);
    uint y0 = uint(y);
    uint x1 = min(x0 + 1, kBsdfLutSize - 1);
    uint y1 = min(y0 + 1, kBsdfLutSize - 1);
    float fx = x - float(x0);
    float fy = y - float(y0);
    float v00 = luts[kBsdfLutSheenOffset + y0 * kBsdfLutSize + x0];
    float v10 = luts[kBsdfLutSheenOffset + y0 * kBsdfLutSize + x1];
    float v01 = luts[kBsdfLutSheenOffset + y1 * kBsdfLutSize + x0];
    float v11 = luts[kBsdfLutSheenOffset + y1 * kBsdfLutSize + x1];
    return lerp(lerp(v00, v10, fx), lerp(v01, v11, fx), fy);
}
