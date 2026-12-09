// SPDX-License-Identifier: Apache-2.0
// Light sampling shared by the real-time direct pass and the reference path tracer
// (docs/rendering.md §3.3, §3.4), so both integrate the same emitters:
// - directional with radius 0: a delta direction carrying illuminance in lux;
// - directional with angular radius R > 0: a limb-darkened disk of the same illuminance (a sun),
//   sampled uniformly in its cone;
// - spot with radius 0: a delta point carrying intensity in candela;
// - spot with radius R > 0: a sphere of radiance I / (pi R^2), sampled by its visible cone;
// - rect: a one-sided quad of radiance `intensity` (nits), sampled uniformly by area.
// Spot cone falloff is evaluated along the axis from the light center to the shaded point.

import "kagami/shader_lib/scene.slang";
import "common/sampling.slang";

struct LightSample
{
    float3 direction; // Unit, from the shaded point towards the light.
    float distance;   // Shadow-ray length; stops short of area emitters.
    float3 value;     // Incident radiance over the solid-angle pdf (irradiance for delta lights).
    float pdf;        // Solid-angle pdf; 0 marks a delta light.
    bool valid;
};

float spotFalloff(LightRecord light, float3 fromLight)
{
    if (light.cosOuter <= -1.0)
    {
        return 1.0;
    }
    float cosAxis = dot(fromLight, light.direction);
    return light.cosInner > light.cosOuter ? smoothstep(light.cosOuter, light.cosInner, cosAxis)
                                           : (cosAxis >= light.cosOuter ? 1.0 : 0.0);
}

// 1 - cos of the half-angle a sphere of `radius` subtends at `distance`, stable for small spheres.
float sphereCapHeight(float radius, float distance)
{
    float sin2 = saturate(radius * radius / (distance * distance));
    return sin2 / (1.0 + sqrt(1.0 - sin2));
}

// Solar limb darkening D(mu) = mu^a per channel (Neckel & Labs 1994 power-law fit, red to blue),
// mu the cosine of the emission angle on the disk.
static const float3 kLimbDarkening = float3(0.397, 0.503, 0.652);

// Radiance of a directional light's disk at angle cos `cosAngle` from its center:
// L0 D(mu), with L0 chosen so that the disk delivers the light's illuminance at normal incidence
// (docs/rendering.md §3.4): int L0 D(mu) cos dw = 2 pi sin^2 R L0 / (a + 2) = E.
float3 diskRadiance(LightRecord light, float cosAngle)
{
    float sinR = sin(light.radius);
    float sin2 = saturate(1.0 - cosAngle * cosAngle);
    float mu = sqrt(saturate(1.0 - sin2 / (sinR * sinR)));
    float3 l0 = (kLimbDarkening + 2.0) / (2.0 * kPi * sinR * sinR);
    return light.color * light.intensity * l0 * pow(float3(mu), kLimbDarkening);
}

// 1 - cos(R) of a directional light's disk, stable for small R.
float diskCapHeight(LightRecord light)
{
    float s = sin(0.5 * light.radius);
    return 2.0 * s * s;
}

// Unit direction at polar cos `cosTheta`, azimuth `phi` around `axis`.
float3 coneDirection(float3 axis, float cosTheta, float phi)
{
    float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));
    float3 t;
    float3 b;
    basis(axis, t, b);
    return normalize(t * (sinTheta * cos(phi)) + b * (sinTheta * sin(phi)) + axis * cosTheta);
}

float rectArea(LightRecord light)
{
    return 4.0 * length(light.tangent) * length(light.bitangent);
}

// One sample of `light` seen from `p`; `u` is uniform in [0, 1)^2 (ignored by delta lights).
LightSample sampleLight(LightRecord light, float3 p, float2 u)
{
    LightSample s;
    s.direction = float3(0.0, 0.0, 1.0);
    s.distance = 0.0;
    s.value = float3(0.0);
    s.pdf = 0.0;
    s.valid = false;
    if (light.type == kLightDirectional)
    {
        s.distance = 1e30;
        s.valid = true;
        if (light.radius <= 0.0)
        {
            s.direction = -light.direction;
            s.value = light.color * light.intensity;
            return s;
        }
        float cap = diskCapHeight(light);
        float cosTheta = 1.0 - u.x * cap;
        s.direction = coneDirection(-light.direction, cosTheta, 2.0 * kPi * u.y);
        s.pdf = 1.0 / (2.0 * kPi * cap);
        s.value = diskRadiance(light, cosTheta) / s.pdf;
        return s;
    }
    if (light.type == kLightSpot)
    {
        float3 toLight = light.position - p;
        float d2 = dot(toLight, toLight);
        if (d2 <= max(light.radius * light.radius, 1e-12))
        {
            return s;
        }
        float distance = sqrt(d2);
        float3 axis = toLight / distance;
        float falloff = spotFalloff(light, -axis);
        if (light.radius <= 0.0)
        {
            s.direction = axis;
            s.distance = distance;
            s.value = light.color * (light.intensity * falloff / d2);
            s.valid = true;
            return s;
        }
        // Uniform direction in the cone the sphere subtends.
        float cap = sphereCapHeight(light.radius, distance);
        float cosTheta = 1.0 - u.x * cap;
        s.direction = coneDirection(axis, cosTheta, 2.0 * kPi * u.y);
        float along = distance * cosTheta;
        s.distance = max(along - sqrt(max(light.radius * light.radius - (d2 - along * along), 0.0)), 0.0);
        s.pdf = 1.0 / (2.0 * kPi * cap);
        s.value = light.color * (light.intensity * falloff / (kPi * light.radius * light.radius)) / s.pdf;
        s.valid = true;
        return s;
    }
    // Rect: one uniformly distributed point; solid-angle pdf = d^2 / (area * cos_light).
    float2 r = u * 2.0 - 1.0;
    float3 q = light.position + light.tangent * r.x + light.bitangent * r.y;
    float3 toLight = q - p;
    float d2 = dot(toLight, toLight);
    if (d2 <= 1e-12)
    {
        return s;
    }
    float distance = sqrt(d2);
    s.direction = toLight / distance;
    float cosLight = dot(-s.direction, light.direction);
    if (cosLight <= 0.0)
    {
        return s;
    }
    s.pdf = d2 / (rectArea(light) * cosLight);
    s.value = light.color * light.intensity / s.pdf;
    // Stop short of the emitter's own surface (its light proxy).
    s.distance = distance * 0.999;
    s.valid = true;
    return s;
}

struct LightHit
{
    float distance;
    float3 radiance; // Emitted towards the ray origin.
    float pdf;       // Solid-angle pdf with which sampleLight produces this direction.
};

// Where the ray `p + t l` meets the area emitter `light` (rects, spheres and directional disks,
// which are at distance 1e30; delta lights are never hit). Returns false on a miss.
bool intersectLight(LightRecord light, float3 p, float3 l, out LightHit hit)
{
    hit.distance = 0.0;
    hit.radiance = float3(0.0);
    hit.pdf = 0.0;
    if (light.type == kLightDirectional)
    {
        float cap = diskCapHeight(light);
        float cosAngle = dot(l, -light.direction);
        if (light.radius <= 0.0 || 1.0 - cosAngle > cap)
        {
            return false;
        }
        hit.distance = 1e30;
        hit.pdf = 1.0 / (2.0 * kPi * cap);
        hit.radiance = diskRadiance(light, cosAngle);
        return true;
    }
    if (light.type == kLightSpot)
    {
        if (light.radius <= 0.0)
        {
            return false;
        }
        float3 toLight = light.position - p;
        float d2 = dot(toLight, toLight);
        float along = dot(toLight, l);
        float r2 = light.radius * light.radius;
        float h2 = d2 - along * along;
        if (d2 <= r2 || along <= 0.0 || h2 > r2)
        {
            return false;
        }
        float distance = sqrt(d2);
        hit.distance = max(along - sqrt(r2 - h2), 0.0);
        hit.pdf = 1.0 / (2.0 * kPi * sphereCapHeight(light.radius, distance));
        hit.radiance = light.color * (light.intensity * spotFalloff(light, -toLight / distance) / (kPi * r2));
        return true;
    }
    if (light.type != kLightRect)
    {
        return false;
    }
    float facing = dot(l, light.direction);
    if (facing >= 0.0)
    {
        return false; // Behind the one-sided emitter, or parallel to it.
    }
    float t = dot(light.position - p, light.direction) / facing;
    if (t <= 0.0)
    {
        return false;
    }
    float3 q = p + l * t - light.position;
    float x = dot(q, light.tangent) / dot(light.tangent, light.tangent);
    float y = dot(q, light.bitangent) / dot(light.bitangent, light.bitangent);
    if (abs(x) > 1.0 || abs(y) > 1.0)
    {
        return false;
    }
    hit.distance = t;
    hit.pdf = t * t / (rectArea(light) * -facing);
    hit.radiance = light.color * light.intensity;
    return true;
}
