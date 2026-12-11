// SPDX-License-Identifier: Apache-2.0
// Writes the BSDF compensation LUTs once (docs/rendering.md §3.1), integrating the same GGX
// terms bsdf.slang evaluates, so compensation matches the shading code exactly:
//   DFG: E_spec = A * F0 + B * F90 of a white GGX reflection lobe, per (cos(theta_v), roughness).
//   E_t: reflection + transmission albedo of a rough dielectric interface, per (cos(theta_v),
//        roughness, IOR) for entering (eta = ior) and exiting (eta = 1 / ior) rays.
//   Sheen: E of a white Charlie sheen lobe, per (cos(theta_v), sheen roughness), which the layers
//        under it lose (Estevez & Kulla 2017 albedo scaling).

import "kagami/shader_lib/passes.slang";
import "kagami/shader_lib/scene.slang";
import "common/bsdf.slang";
import "common/sampling.slang";

[[vk::push_constant]] ConstantBuffer<BsdfLutParams> gParams;

static const uint kLutSamples = 1024;

float2 hammersley(uint i)
{
    return float2((float(i) + 0.5) / float(kLutSamples), float(reversebits(i)) * 2.3283064365386963e-10);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void bsdfLutsMain(uint3 id : SV_DispatchThreadID)
{
    uint dfgEntries = kBsdfLutSize * kBsdfLutSize;
    uint transmissionEntries = 2 * kBsdfLutIorCount * dfgEntries;
    uint sheenStart = dfgEntries + transmissionEntries;
    uint index = id.x;
    if (index >= sheenStart + dfgEntries)
    {
        return;
    }
    uint entry = index < dfgEntries ? index : (index < sheenStart ? index - dfgEntries : index - sheenStart);
    uint x = entry % kBsdfLutSize;
    uint y = (entry / kBsdfLutSize) % kBsdfLutSize;
    float nv = (float(x) + 0.5) / float(kBsdfLutSize);
    float roughness = lutRoughness(y);
    float alpha = roughness * roughness;
    float a2 = alpha * alpha;
    float3 v = float3(sqrt(1.0 - nv * nv), 0.0, nv);
    float g1 = smithG1(nv, a2);

    if (index >= sheenStart)
    {
        // Uniform hemisphere sampling: the lobe is wide, and cosine sampling would divide by n·l.
        float sheenAlpha = max(roughness, 0.07) * max(roughness, 0.07);
        float e = 0.0;
        for (uint i = 0; i < kLutSamples; ++i)
        {
            float2 u = hammersley(i);
            float z = u.x;
            float r = sqrt(max(1.0 - z * z, 0.0));
            float phi = 2.0 * kPi * u.y;
            float3 l = float3(r * cos(phi), r * sin(phi), z);
            float3 h = normalize(v + l);
            e += charlieLobe(nv, z, h.z, sheenAlpha) * (2.0 * kPi);
        }
        gParams.luts[kBsdfLutSheenOffset + entry] = saturate(e / float(kLutSamples));
        return;
    }

    if (index < dfgEntries)
    {
        float2 ab = float2(0.0);
        for (uint i = 0; i < kLutSamples; ++i)
        {
            float3 h = sampleVndf(v, alpha, hammersley(i));
            float3 l = reflect(-v, h);
            if (l.z <= 0.0)
            {
                continue;
            }
            float g = smithG2(nv, l.z, a2) / g1;
            float fc = pow(saturate(1.0 - dot(v, h)), 5.0);
            ab += float2(1.0 - fc, fc) * g;
        }
        ab /= float(kLutSamples);
        gParams.luts[2 * entry] = ab.x;
        gParams.luts[2 * entry + 1] = ab.y;
        return;
    }

    uint iorIndex = (entry / dfgEntries) % kBsdfLutIorCount;
    uint exiting = entry / (dfgEntries * kBsdfLutIorCount);
    float ior = lutIor(iorIndex);
    float eta = exiting != 0 ? 1.0 / ior : ior;
    float albedo = 0.0;
    for (uint i = 0; i < kLutSamples; ++i)
    {
        float3 h = sampleVndf(v, alpha, hammersley(i));
        float vh = dot(v, h);
        if (vh <= 0.0)
        {
            continue;
        }
        // Expected value over the Fresnel choice, as sampleBsdf takes it stochastically.
        float fresnel = fresnelDielectric(vh, eta);
        float3 r = reflect(-v, h);
        if (r.z > 0.0)
        {
            albedo += fresnel * smithG2(nv, r.z, a2) / g1;
        }
        if (fresnel < 1.0)
        {
            float3 t = refract(-v, h, 1.0 / eta);
            if (t.z < 0.0)
            {
                albedo += (1.0 - fresnel) * smithG2(nv, t.z, a2) / g1;
            }
        }
    }
    gParams.luts[transmissionLutIndex(exiting, iorIndex, y, x)] = albedo / float(kLutSamples);
}
