// SPDX-License-Identifier: Apache-2.0
// Direct lighting with inline RayQuery shadow rays (Charter §9.4, §10). Plain light sampling:
// every light is evaluated once per call (rect lights with one stochastic sample).

import "kagami/shader_lib/bindless.slang";
import "kagami/shader_lib/scene.slang";
import "common/geometry.slang";
import "common/material.slang";
import "common/random.slang";
import "common/sampling.slang";

// Diffuse color of the Lambertian lobe.
float3 diffuseAlbedo(MaterialSample m)
{
    return m.baseColor * (1.0 - m.metallic);
}

// glTF metallic-roughness BRDF times cos(theta_l): Lambert diffuse plus GGX specular with
// height-correlated Smith visibility and Schlick Fresnel.
float3 evaluateBrdfCos(MaterialSample m, float3 v, float3 l)
{
    float3 n = m.normal;
    float nl = dot(n, l);
    float nv = dot(n, v);
    if (nl <= 0.0 || nv <= 0.0)
    {
        return float3(0.0);
    }
    float3 h = normalize(v + l);
    float nh = saturate(dot(n, h));
    float vh = saturate(dot(v, h));
    float a = m.roughness * m.roughness;
    float a2 = a * a;
    float d = a2 / (kPi * pow(nh * nh * (a2 - 1.0) + 1.0, 2.0));
    float visibility = 0.5 / (nl * sqrt(nv * nv * (1.0 - a2) + a2) + nv * sqrt(nl * nl * (1.0 - a2) + a2));
    float3 f0 = lerp(float3(0.04 * m.specular), m.baseColor, m.metallic);
    float3 fresnel = f0 + (1.0 - f0) * pow(1.0 - vh, 5.0);
    float3 specular = fresnel * (d * visibility);
    float3 diffuse = diffuseAlbedo(m) / kPi;
    return (diffuse + specular) * nl;
}

// True when nothing blocks the segment from `origin` along `direction` up to `distance`.
bool unoccluded(uint tlas, float3 origin, float3 direction, float distance)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = distance;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> query;
    query.TraceRayInline(gAccelerationStructures[NonUniformResourceIndex(tlas)], RAY_FLAG_NONE, 0xFF, ray);
    while (query.Proceed())
    {
    }
    return query.CommittedStatus() == COMMITTED_NOTHING;
}

// Reflected radiance (nits) from every light at surface point `p` seen from direction `v`.
// `geometric` is the geometric normal on the viewer's side, used to offset shadow rays.
float3 directLighting(FrameConstants* frame, float3 p, float3 geometric, float3 v, MaterialSample m,
                      inout Random random)
{
    float3 origin = offsetRayOrigin(p, geometric);
    float3 radiance = float3(0.0);
    for (uint i = 0; i < frame.lightCount; ++i)
    {
        LightRecord light = frame.lights[i];
        float3 l;
        float distance;
        float3 irradiance; // Illuminance on a surface facing the light, times color.
        if (light.type == kLightDirectional)
        {
            l = -light.direction;
            distance = 1e30;
            irradiance = light.color * light.intensity;
        }
        else if (light.type == kLightSpot)
        {
            float3 toLight = light.position - p;
            float d2 = dot(toLight, toLight);
            if (d2 <= 1e-12)
            {
                continue;
            }
            distance = sqrt(d2);
            l = toLight / distance;
            float cosAxis = dot(-l, light.direction);
            float falloff = 1.0;
            if (light.cosOuter > -1.0)
            {
                falloff = light.cosInner > light.cosOuter
                              ? smoothstep(light.cosOuter, light.cosInner, cosAxis)
                              : (cosAxis >= light.cosOuter ? 1.0 : 0.0);
            }
            irradiance = light.color * (light.intensity * falloff / d2);
        }
        else
        {
            // Rect: one uniformly distributed point, solid-angle pdf = d^2 / (area * cos_light).
            float2 u = random.next2() * 2.0 - 1.0;
            float3 q = light.position + light.tangent * u.x + light.bitangent * u.y;
            float3 toLight = q - p;
            float d2 = dot(toLight, toLight);
            if (d2 <= 1e-12)
            {
                continue;
            }
            distance = sqrt(d2);
            l = toLight / distance;
            float cosLight = dot(-l, light.direction);
            if (cosLight <= 0.0)
            {
                continue;
            }
            float area = 4.0 * length(light.tangent) * length(light.bitangent);
            irradiance = light.color * (light.intensity * area * cosLight / d2);
            // Stop short of the emitter's own surface.
            distance *= 0.999;
        }
        if (dot(l, geometric) <= 0.0)
        {
            continue;
        }
        float3 contribution = evaluateBrdfCos(m, v, l) * irradiance;
        if (any(contribution > 0.0) && unoccluded(frame.tlas, origin, l, distance))
        {
            radiance += contribution;
        }
    }
    return radiance;
}
