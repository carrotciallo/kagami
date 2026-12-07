// SPDX-License-Identifier: Apache-2.0
// Sampling helpers.

static const float kPi = 3.14159265358979;

// Orthonormal basis around a unit normal (Duff et al. 2017).
void basis(float3 n, out float3 t, out float3 b)
{
    float s = n.z >= 0.0 ? 1.0 : -1.0;
    float a = -1.0 / (s + n.z);
    float c = n.x * n.y * a;
    t = float3(1.0 + s * n.x * n.x * a, s * c, -s * n.x);
    b = float3(c, s + n.y * n.y * a, -n.y);
}

// Cosine-weighted direction on the hemisphere around n; pdf = cos(theta) / pi.
float3 sampleCosineHemisphere(float3 n, float2 u)
{
    float r = sqrt(u.x);
    float phi = 2.0 * kPi * u.y;
    float3 t;
    float3 b;
    basis(n, t, b);
    float z = sqrt(max(0.0, 1.0 - u.x));
    return normalize(t * (r * cos(phi)) + b * (r * sin(phi)) + n * z);
}
