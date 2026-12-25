// SPDX-License-Identifier: Apache-2.0
#pragma once

// CPU math types and conventions (Charter §4, §6.3).
//
// - World space is right-handed: +X right, +Y up, -Z forward. 1.0 = 1 m. Angles in radians.
// - Rotations are unit quaternions stored (x, y, z, w).
// - Mat4 is stored row-major and multiplies column vectors (v' = M * v), matching the Slang
//   `-matrix-layout-row-major` build and `mul(M, v)` in shaders (see shader_lib/types.hpp).
// - Absolute world positions are double (Vec3d); the GPU only sees camera-relative float32.
// - Projection is infinite reverse-Z with the Vulkan NDC Y flip folded in.

#include <array>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <numbers>
#include <type_traits>

namespace kagami {

inline constexpr float kPi = std::numbers::pi_v<float>;
inline constexpr double kPiD = std::numbers::pi;

/// The smallest multiple of `alignment` that is not below `value`.
template <std::unsigned_integral T>
[[nodiscard]] constexpr T alignUp(T value, std::type_identity_t<T> alignment) noexcept {
    return (value + alignment - 1) / alignment * alignment;
}

struct Vec2 {
    float x = 0.0F;
    float y = 0.0F;

    friend constexpr bool operator==(const Vec2&, const Vec2&) = default;
};

struct Vec3 {
    float x = 0.0F;
    float y = 0.0F;
    float z = 0.0F;

    friend constexpr bool operator==(const Vec3&, const Vec3&) = default;
    constexpr Vec3& operator+=(const Vec3& o) noexcept {
        x += o.x;
        y += o.y;
        z += o.z;
        return *this;
    }
    constexpr Vec3& operator-=(const Vec3& o) noexcept {
        x -= o.x;
        y -= o.y;
        z -= o.z;
        return *this;
    }
    constexpr Vec3& operator*=(float s) noexcept {
        x *= s;
        y *= s;
        z *= s;
        return *this;
    }
};

struct Vec4 {
    float x = 0.0F;
    float y = 0.0F;
    float z = 0.0F;
    float w = 0.0F;

    friend constexpr bool operator==(const Vec4&, const Vec4&) = default;
};

/// Absolute world-space position (CPU only).
struct Vec3d {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;

    friend constexpr bool operator==(const Vec3d&, const Vec3d&) = default;
};

// --- Vec3 ------------------------------------------------------------------------------------

[[nodiscard]] constexpr Vec3 operator+(Vec3 a, const Vec3& b) noexcept {
    return a += b;
}
[[nodiscard]] constexpr Vec3 operator-(Vec3 a, const Vec3& b) noexcept {
    return a -= b;
}
[[nodiscard]] constexpr Vec3 operator*(Vec3 a, float s) noexcept {
    return a *= s;
}
[[nodiscard]] constexpr Vec3 operator*(float s, Vec3 a) noexcept {
    return a *= s;
}
[[nodiscard]] constexpr Vec3 operator-(const Vec3& a) noexcept {
    return {-a.x, -a.y, -a.z};
}

[[nodiscard]] constexpr float dot(const Vec3& a, const Vec3& b) noexcept {
    return (a.x * b.x) + (a.y * b.y) + (a.z * b.z);
}

[[nodiscard]] constexpr Vec3 cross(const Vec3& a, const Vec3& b) noexcept {
    return {(a.y * b.z) - (a.z * b.y), (a.z * b.x) - (a.x * b.z), (a.x * b.y) - (a.y * b.x)};
}

[[nodiscard]] inline float length(const Vec3& v) noexcept {
    return std::sqrt(dot(v, v));
}

[[nodiscard]] inline Vec3 normalize(const Vec3& v) noexcept {
    return v * (1.0F / length(v));
}

// --- Vec3d / large-world coordinates ----------------------------------------------------------

[[nodiscard]] constexpr Vec3d operator+(const Vec3d& a, const Vec3d& b) noexcept {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}
[[nodiscard]] constexpr Vec3d operator-(const Vec3d& a, const Vec3d& b) noexcept {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}

[[nodiscard]] constexpr Vec3d lerp(const Vec3d& a, const Vec3d& b, double t) noexcept {
    return {std::lerp(a.x, b.x, t), std::lerp(a.y, b.y, t), std::lerp(a.z, b.z, t)};
}
/// `t` in [0, 1] with a slow start and end.
[[nodiscard]] constexpr double smoothStep(double t) noexcept {
    return t * t * (3.0 - (2.0 * t));
}

/// Converts an absolute position to the float32 camera-relative space the GPU uses (§6.3).
/// The subtraction happens in double, so precision is lost only in the final narrowing.
[[nodiscard]] constexpr Vec3 toCameraRelative(const Vec3d& world, const Vec3d& origin) noexcept {
    const Vec3d relative = world - origin;
    return {static_cast<float>(relative.x), static_cast<float>(relative.y),
            static_cast<float>(relative.z)};
}

// --- Quaternion -------------------------------------------------------------------------------

struct Quat {
    float x = 0.0F;
    float y = 0.0F;
    float z = 0.0F;
    float w = 1.0F;

    friend constexpr bool operator==(const Quat&, const Quat&) = default;
};

/// Rotation of `angle` radians about the unit vector `axis` (right-hand rule).
[[nodiscard]] inline Quat quatFromAxisAngle(const Vec3& axis, float angle) noexcept {
    const float half = angle * 0.5F;
    const float s = std::sin(half);
    return {axis.x * s, axis.y * s, axis.z * s, std::cos(half)};
}

/// Hamilton product: applying the result rotates by `b` first, then by `a`.
[[nodiscard]] constexpr Quat operator*(const Quat& a, const Quat& b) noexcept {
    return {(a.w * b.x) + (a.x * b.w) + (a.y * b.z) - (a.z * b.y),
            (a.w * b.y) - (a.x * b.z) + (a.y * b.w) + (a.z * b.x),
            (a.w * b.z) + (a.x * b.y) - (a.y * b.x) + (a.z * b.w),
            (a.w * b.w) - (a.x * b.x) - (a.y * b.y) - (a.z * b.z)};
}

[[nodiscard]] constexpr Quat conjugate(const Quat& q) noexcept {
    return {-q.x, -q.y, -q.z, q.w};
}

[[nodiscard]] inline Quat normalize(const Quat& q) noexcept {
    const float inv = 1.0F / std::sqrt((q.x * q.x) + (q.y * q.y) + (q.z * q.z) + (q.w * q.w));
    return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

/// From `a` to `b` the short way.
[[nodiscard]] inline Quat nlerp(const Quat& a, Quat b, float t) noexcept {
    // Equal ends return exactly: the blend and renormalization would move the last bits with `t`,
    // and the renderer keys lighting history on a light's bytes.
    if (a == b) {
        return b;
    }
    if ((a.x * b.x) + (a.y * b.y) + (a.z * b.z) + (a.w * b.w) < 0.0F) {
        b = Quat{-b.x, -b.y, -b.z, -b.w};
    }
    const float s = 1.0F - t;
    return normalize(Quat{(a.x * s) + (b.x * t), (a.y * s) + (b.y * t), (a.z * s) + (b.z * t),
                          (a.w * s) + (b.w * t)});
}

/// Rotates `v` by the unit quaternion `q`.
[[nodiscard]] constexpr Vec3 rotate(const Quat& q, const Vec3& v) noexcept {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t = 2.0F * cross(u, v);
    return v + (q.w * t) + cross(u, t);
}

// --- Matrices ---------------------------------------------------------------------------------

/// 4x4 float matrix, row-major storage, column-vector convention.
struct Mat4 {
    std::array<Vec4, 4> rows{};

    [[nodiscard]] static constexpr Mat4 identity() noexcept {
        return {{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}}};
    }

    friend constexpr bool operator==(const Mat4&, const Mat4&) = default;
};

[[nodiscard]] constexpr Mat4 operator*(const Mat4& a, const Mat4& b) noexcept {
    Mat4 r;
    for (std::size_t i = 0; i < 4; ++i) {
        const Vec4& row = a.rows[i];
        r.rows[i] = {
            (row.x * b.rows[0].x) + (row.y * b.rows[1].x) + (row.z * b.rows[2].x) +
                (row.w * b.rows[3].x),
            (row.x * b.rows[0].y) + (row.y * b.rows[1].y) + (row.z * b.rows[2].y) +
                (row.w * b.rows[3].y),
            (row.x * b.rows[0].z) + (row.y * b.rows[1].z) + (row.z * b.rows[2].z) +
                (row.w * b.rows[3].z),
            (row.x * b.rows[0].w) + (row.y * b.rows[1].w) + (row.z * b.rows[2].w) +
                (row.w * b.rows[3].w),
        };
    }
    return r;
}

[[nodiscard]] constexpr Vec4 operator*(const Mat4& m, const Vec4& v) noexcept {
    const auto row = [&v](const Vec4& r) {
        return (r.x * v.x) + (r.y * v.y) + (r.z * v.z) + (r.w * v.w);
    };
    return {row(m.rows[0]), row(m.rows[1]), row(m.rows[2]), row(m.rows[3])};
}

/// Rigid transform: rotate by `rotation`, then translate by `translation`.
[[nodiscard]] constexpr Mat4 makeRigidTransform(const Quat& rotation,
                                                const Vec3& translation) noexcept {
    const Vec3 xAxis = rotate(rotation, {1, 0, 0});
    const Vec3 yAxis = rotate(rotation, {0, 1, 0});
    const Vec3 zAxis = rotate(rotation, {0, 0, 1});
    return {{{
        {xAxis.x, yAxis.x, zAxis.x, translation.x},
        {xAxis.y, yAxis.y, zAxis.y, translation.y},
        {xAxis.z, yAxis.z, zAxis.z, translation.z},
        {0, 0, 0, 1},
    }}};
}

/// View matrix (world -> view) for a camera at `position` with orientation `rotation`.
/// The camera looks down its local -Z with +Y up.
[[nodiscard]] constexpr Mat4 makeViewMatrix(const Quat& rotation, const Vec3& position) noexcept {
    const Quat inverse = conjugate(rotation);
    return makeRigidTransform(inverse, -rotate(inverse, position));
}

/// Infinite reverse-Z perspective projection for Vulkan (Charter §4): view-space depth
/// -near maps to NDC z = 1 and depth -infinity maps to z = 0; NDC +Y points down.
[[nodiscard]] inline Mat4 makeInfiniteReverseZPerspective(float verticalFov, float aspect,
                                                          float nearPlane) noexcept {
    const float f = 1.0F / std::tan(verticalFov * 0.5F);
    return {{{
        {f / aspect, 0, 0, 0},
        {0, -f, 0, 0},
        {0, 0, 0, nearPlane},
        {0, 0, -1, 0},
    }}};
}

/// Reverse-Z orthographic projection for Vulkan: a view `height` meters high; view-space depth
/// -near maps to NDC z = 1 and depth -far to z = 0; NDC +Y points down.
[[nodiscard]] constexpr Mat4 makeReverseZOrthographic(float height, float aspect, float nearPlane,
                                                      float farPlane) noexcept {
    const float f = 2.0F / height;
    const float range = 1.0F / (farPlane - nearPlane);
    return {{{
        {f / aspect, 0, 0, 0},
        {0, -f, 0, 0},
        {0, 0, range, farPlane * range},
        {0, 0, 0, 1},
    }}};
}

/// 3x3 double matrix used for color-space math, row-major.
struct Mat3d {
    std::array<std::array<double, 3>, 3> m{};

    friend constexpr bool operator==(const Mat3d&, const Mat3d&) = default;
};

[[nodiscard]] constexpr Mat3d operator*(const Mat3d& a, const Mat3d& b) noexcept {
    Mat3d r;
    for (std::size_t i = 0; i < 3; ++i) {
        for (std::size_t j = 0; j < 3; ++j) {
            r.m[i][j] = (a.m[i][0] * b.m[0][j]) + (a.m[i][1] * b.m[1][j]) + (a.m[i][2] * b.m[2][j]);
        }
    }
    return r;
}

[[nodiscard]] constexpr Vec3d operator*(const Mat3d& a, const Vec3d& v) noexcept {
    return {(a.m[0][0] * v.x) + (a.m[0][1] * v.y) + (a.m[0][2] * v.z),
            (a.m[1][0] * v.x) + (a.m[1][1] * v.y) + (a.m[1][2] * v.z),
            (a.m[2][0] * v.x) + (a.m[2][1] * v.y) + (a.m[2][2] * v.z)};
}

/// Inverse of a non-singular 3x3 matrix.
[[nodiscard]] constexpr Mat3d inverse(const Mat3d& a) noexcept {
    const auto& m = a.m;
    const double c00 = (m[1][1] * m[2][2]) - (m[1][2] * m[2][1]);
    const double c01 = (m[1][2] * m[2][0]) - (m[1][0] * m[2][2]);
    const double c02 = (m[1][0] * m[2][1]) - (m[1][1] * m[2][0]);
    const double invDet = 1.0 / ((m[0][0] * c00) + (m[0][1] * c01) + (m[0][2] * c02));
    Mat3d r;
    r.m[0] = {c00 * invDet, ((m[0][2] * m[2][1]) - (m[0][1] * m[2][2])) * invDet,
              ((m[0][1] * m[1][2]) - (m[0][2] * m[1][1])) * invDet};
    r.m[1] = {c01 * invDet, ((m[0][0] * m[2][2]) - (m[0][2] * m[2][0])) * invDet,
              ((m[0][2] * m[1][0]) - (m[0][0] * m[1][2])) * invDet};
    r.m[2] = {c02 * invDet, ((m[0][1] * m[2][0]) - (m[0][0] * m[2][1])) * invDet,
              ((m[0][0] * m[1][1]) - (m[0][1] * m[1][0])) * invDet};
    return r;
}

} // namespace kagami
